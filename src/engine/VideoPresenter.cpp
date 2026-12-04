#include "veyra/engine/VideoPresenter.h"
#include "veyra/engine/PushFrameThumb.h"
#include "veyra/engine/PresentationGeometry.h"
#include "veyra/pipeline/EnhanceGraph.h"
#include "veyra/gfx/D3D12DeviceContext.h"
#include "veyra/gfx/CommandSlotRing.h"
#include "veyra/sink/ImageExportSink.h"
#include <array>
#include <memory>
#include <thread>
#include <cmath>
#include <cstdlib>
#include <string_view>
#include <dwmapi.h>
#pragma comment(lib, "dwmapi.lib")
#include "veyra/gfx/NvidiaVrrProfile.h"
#include "veyra/engine/PushLegacyEnv.h"
#include "veyra/engine/PushBlitAhead.h"
#include "veyra/diagnostics/FrameMetrics.h"
// [fg-health] names GPU stages by their index in diagnostics::GpuStage (PushFgHealth.h kPushHealthStages).
static_assert(unsigned(veyra::diagnostics::GpuStage::Color)==0&&unsigned(veyra::diagnostics::GpuStage::Fg1)==5&&unsigned(veyra::diagnostics::GpuStage::Fg2)==6&&
              unsigned(veyra::diagnostics::GpuStage::FgBatch)==12&&unsigned(veyra::diagnostics::GpuStage::Blit)==13&&
              unsigned(veyra::diagnostics::GpuStage::BaseTail)==35&&unsigned(veyra::diagnostics::GpuStage::VfgCapture)==36&&
              unsigned(veyra::diagnostics::GpuStage::RealCompose)==37&&unsigned(veyra::diagnostics::GpuStage::HudGuard)==38,"PushFgHealth.h kPushHealthStages");
namespace veyra::engine {
VideoPresenter::VideoPresenter()=default;
VideoPresenter::~VideoPresenter(){close();}

bool VideoPresenter::beginSourceInput(uint64_t stallUs){
    if(!reflexInputFrame_&&reflex_.active())reflexInputFrame_=reflex_.begin(stallUs);
    auto* xess=sink_.xess();if(!xess)return true;
    // Waiting/filtered inputs keep the same preparation ID. Do not sleep again
    // until one accepted source has been submitted to the enhancement graph.
    if(!xessInputId_)xessInputId_=xess->beginInput();
    return xessInputId_!=0;
}
void VideoPresenter::sourceArrived(int64_t arrival100ns,bool physicalCapture,bool frameGeneration,uint64_t mailboxReplaced){
    // Stream "present" R11. NVIDIA low latency calls NvAPI_D3D_Sleep once per source frame BEFORE the capture sample is
    // read (beginSourceInput). The console and the card time the samples, not us; one pair is in flight (the pickup gate)
    // and DXGI holds at most one present (maximum latency 1 with the waitable object), so there is no render queue for the
    // Sleep to shorten (reasoning from the code, not a measurement). A Sleep that ends before the sample arrives overlaps
    // the engine's idle wait; the part that ends AFTER the sample arrived delays our read of a sample that already exists,
    // so up to that much is added to that real frame (slack before its deadline can absorb part of it).
    // NVIDIA's documentation (nvapi.h, NvAPI_D3D_Sleep / NvAPI_D3D_SetSleepMode) says that with low latency mode on and the
    // Sleep NOT called "after several frames, the driver would fallback to sleep at its less optimal spot", i.e. somewhere
    // we do not control. So the Sleep is not skipped; it is BOUNDED: it keeps being called once per source frame, and only
    // when it KEEPS running past the samples' arrival (PushReflexOverrunGuard: warm-up, then two consecutive blocks of 60
    // measured sleeps with at least 4 over 0.5 ms each) does low latency end, for the rest of this source session (this
    // presenter's life; a reconfiguration does not bring it back). Ending it is one SetSleepMode(off) call, as the existing
    // stall guard does: the Sleep and the latency markers stop; the low queue, maximum latency 1, sync and VRR settings
    // stay as they are (EngineController only changes the status line). Only a live capture card with frame generation;
    // VEYRA_TEST_RP_LEGACY_REFLEX_SLEEP=1 (or PACKAGE14 / PACKAGE13) keeps Package 14's behaviour. The measurement is
    // always on ([fg-health] reflex*). mailboxReplaced: the capture mailbox's replacement count (0 for other sources);
    // when it moved since the last sample read, the sample that arrived during the Sleep may have been replaced by a later
    // one, so the overrun is unknown (review N7), not 0.
    const int64_t start=reflex_.lastSleepStart100ns(),end=reflex_.lastSleepEnd100ns();
    const bool replaced=mailboxReplaced!=lastMailboxReplaced_;lastMailboxReplaced_=mailboxReplaced;
    pushFgHealth().reflexState(reflex_.active()?1:(reflex_.stalled()||reflexGuard_.ended())?2:0);
    if(!end||end==reflexSleepSeen100ns_)return;   // no Sleep since the last sample read
    reflexSleepSeen100ns_=end;
    const double overrun=replaced?-1.0:pushReflexOverrunMs(start,end,arrival100ns);
    pushFgHealth().reflexSleep(double(end-start)/10000.0,overrun);
    if(!reflex_.active()||!pushReflexGuardApplies(physicalCapture,frameGeneration,reflexGuardLegacy_))return;
    if(reflexGuard_.observe(double(arrival100ns)/10000.0,overrun))reflex_.endForOverrun(PushReflexOverrunGuard::kBadBlocks*PushReflexOverrunGuard::kBlock,overrun);
}
bool VideoPresenter::beginSourceProcessing(){
    auto* xess=sink_.xess();return !xess||(beginSourceInput()&&xess->beginProcessing(xessInputId_));
}
void VideoPresenter::sourceProcessed(pipeline::FrameIdentity identity){
    if(!xessInputId_)return;
    xessWork_[xessWorkPosition_]={identity,xessInputId_};
    xessWorkPosition_=(xessWorkPosition_+1)%xessWork_.size();xessInputId_=0;
}
bool VideoPresenter::open(gfx::D3D12DeviceContext& ctx,HWND window,pipeline::EnhanceGraph& graph,bool captureCompatible,bool mediaClockPaced) {
    const bool reuse=sink_.swapChain()&&!sink_.xess()&&!graph.xessEnabled()&&window_==window&&
        presentationDevice_==ctx.device()&&presentationFormat_==graph.outputFormat()&&
        captureCompatible_==captureCompatible&&presentationQueue_;
    if(reuse){if(!prepareGraphChange())return false;}
    else close();
    RECT rc{};
    if(!IsWindow(window)||!GetClientRect(window,&rc)){
        veyra::log::warn("present","presentation creation cancelled: target window is no longer available");
        return false;
    }
    // A graph change on the same chain (reuse) keeps the display state and the
    // VRR presentation; a new chain starts them at the end (startDisplayState).
    viewWidth_=viewHeight_=0;bufferMonitor_=nullptr;monitorWidth_=monitorHeight_=0;
    ++generation_;
    Status st=Status::Ok;
    // Keep one presentation queue for the native chain's lifetime. A later
    // FG/compute switch can reuse it instead of replacing the HWND's chain.
    if(!reuse&&!graph.xessEnabled()){
        D3D12_COMMAND_QUEUE_DESC desc{};desc.Type=D3D12_COMMAND_LIST_TYPE_DIRECT;
        wchar_t requestedPriority[16]{};
        if(GetEnvironmentVariableW(L"VEYRA_TEST_PRESENT_QUEUE_PRIORITY",requestedPriority,16)&&std::wstring_view(requestedPriority)==L"high"){
            D3D12_FEATURE_DATA_COMMAND_QUEUE_PRIORITY support{desc.Type,D3D12_COMMAND_QUEUE_PRIORITY_HIGH,FALSE};
            const HRESULT queried=ctx.device()->CheckFeatureSupport(D3D12_FEATURE_COMMAND_QUEUE_PRIORITY,&support,sizeof(support));
            if(SUCCEEDED(queried)&&support.PriorityForTypeIsSupported)desc.Priority=D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
            veyra::log::info("present-priority",std::format("requested=HIGH supported={} queryHr=0x{:X} selected={}",
                support.PriorityForTypeIsSupported,unsigned(queried),desc.Priority));
        }
        HRESULT hr=ctx.device()->CreateCommandQueue(&desc,IID_PPV_ARGS(&presentationQueue_));
        if(SUCCEEDED(hr))presentationQueue_->SetName(L"Veyra presentation queue");   // named in debug-layer / DRED messages
        if(SUCCEEDED(hr))veyra::log::info("present-priority",std::format("actualType={} actualPriority={}",
            unsigned(presentationQueue_->GetDesc().Type),presentationQueue_->GetDesc().Priority));
        if(SUCCEEDED(hr))hr=ctx.device()->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&presentationFence_));
        if(FAILED(hr)){veyra::log::error("present",std::format("application frame-generation presentation queue/fence hr=0x{:X}",unsigned(hr)));close();return false;}
        presentationEvent_=CreateEventW(nullptr,FALSE,FALSE,nullptr);
        if(!presentationEvent_||!presentationRing_.initialize(ctx.device(),presentationQueue_.Get(),presentationFence_.Get(),presentationEvent_,3,st)){close();return false;}
        veyra::log::info("present","native presentation uses persistent independent queue/fence, 3 command slots; shared textures use producer/consumer GPU fences");
    }
    auto* queue=presentationQueue_?presentationQueue_.Get():ctx.directQueue();
    gpuTimer_.initialize(ctx.device(),queue);window_=window;
    presentationDevice_=ctx.device();presentationFormat_=graph.outputFormat();captureCompatible_=captureCompatible;
    gfx::PresentSink::Desc d;d.targetWindow=window;d.width=std::max(1L,rc.right);d.height=std::max(1L,rc.bottom);d.vsync=false;d.tearing=false;
    d.waitable=!GetEnvironmentVariableW(L"VEYRA_TEST_LEGACY_SWAPCHAIN",nullptr,0);
    d.hdr=graph.hdrOutput();d.hdr10=graph.hdr10Output();d.xess=graph.xessEnabled();d.captureCompatible=captureCompatible;d.fgMultiplier=graph.fgMultiplier();
    // Candidate X2 (2026-09-22) tried XeLL pass-through for media-clock-paced
    // sources; the audited provider then rejects generation with -15
    // (LATENCY_REDUCTION_UNSUPPORTED) and Intel's guide states frame
    // generation is disabled unless XeLL is enabled. Keep low latency on.
    // VEYRA_TEST_XESS_LOW_LATENCY=0 remains a diagnostic-only toggle.
    (void)mediaClockPaced;
    wchar_t lowLatency[4]{};
    d.xessLowLatencySleep=!(GetEnvironmentVariableW(L"VEYRA_TEST_XESS_LOW_LATENCY",lowLatency,4)&&lowLatency[0]==L'0');lastXessFrame_={};lastXessIdentity_={};xessWasEnabled_=false;
    if(d.xess){
        bufferMonitor_=MonitorFromWindow(window,MONITOR_DEFAULTTONEAREST);
        MONITORINFO monitor{sizeof(monitor)};
        if(GetMonitorInfoW(bufferMonitor_,&monitor)){
            monitorWidth_=monitor.rcMonitor.right-monitor.rcMonitor.left;monitorHeight_=monitor.rcMonitor.bottom-monitor.rcMonitor.top;
            d.width=std::max(d.width,monitorWidth_);d.height=std::max(d.height,monitorHeight_);
        }
        veyra::log::info("present",std::format("XeSS retained buffers {}x{} client={}x{}; window scaling avoids provider rebuild",d.width,d.height,rc.right,rc.bottom));
    }
    if(!reuse&&!sink_.initialize(ctx.device(),queue,d,st))return false;
    if(!reuse)openSlipstreamExperiments();
    {
        // Stream "present": the rollback switches of what is new since Package 14 (PushLegacy.h), named once per process.
        overlayLegacy_=pushLegacyRestored(PushLegacyPart::VideoOverlay,pushEnvironment());
        reflexGuardLegacy_=pushLegacyRestored(PushLegacyPart::ReflexSleep,pushEnvironment());
        thumbSwitch_=!pushLegacyRestored(PushLegacyPart::FrameProbe17,pushEnvironment());   // stream "s12-pace": the frame probe (PushFrameThumb.h)
        downscaleArea_=!pushLegacyRestored(PushLegacyPart::PresentDownscale17,pushEnvironment());   // stream "s12-pace": the fine-detail choice is allowed
        {   // stream "s12-pace": the kernel the choice uses (area + mild sharpening; VEYRA_EXP_RP_SHRINK_KERNEL=area for the cheaper box, to compare gpu_blit)
            const auto kernel=pushReadEnvironment("VEYRA_EXP_RP_SHRINK_KERNEL");
            shrinkKernelChoice_=(kernel&&*kernel=="area")?PushShrinkKernel::Area:PushShrinkKernel::AreaSharp;
            shrinkLogged_={};
        }
        {   // stream "s12-pace" (review 2 MUST 1): the extra statistics reading per refresh is ON by default: a read-only
            // GetFrameStatistics, made only when the next Present is at least 1 ms away, its worst time logged in [cadence]
            // (extraReadingMaxUs); without it the even-share range is too wide at his coverage and the quick-setup line stays
            // hidden. Off: VEYRA_EXP_RP_STATS_READINGS=0, or the Package 16 restore (StatsReadings17 / PACKAGE16).
            wchar_t v[4]{};
            const bool off=GetEnvironmentVariableW(L"VEYRA_EXP_RP_STATS_READINGS",v,4)==1&&v[0]==L'0';
            statsReadings_=!off&&!pushLegacyRestored(PushLegacyPart::StatsReadings17,pushEnvironment());
            veyra::log::info("present-path",std::format("defaults statsReadings={} (one more frame-statistics reading per refresh on the presenting thread, only when the next Present is at least 1 ms away; "
                "[cadence] extraReadings / extraReadingMaxUs; off: VEYRA_EXP_RP_STATS_READINGS=0 or VEYRA_TEST_RP_LEGACY_STATS_READINGS / PACKAGE16)",statsReadings_?1:0));
        }
        {   // Package 19 (stream "s14-present", B1): the hold on a composed fixed refresh starts over with every graph change.
            // Re-check 1 N1 (3 Dec): OFF by default. Its keep rule judges whole 10 s windows, and his unfocused windows differ by
            // a median 1.47 ms on their own, so a free hold and a +1 ms hold would be decided alike: only with the test line
            // VEYRA_TEST_RP_COMPOSED_HOLD=1 (environment or slipstream.ini) until a per-frame delay measure exists.
            composedHoldSwitch_=pushComposedHoldEnabled(push_legacy_detail::one(pushEnvironment(),kPushComposedHoldTestLine),
                                                        pushLegacyRestored(PushLegacyPart::ComposedHold19,pushEnvironment()));
            composedHold_=PushComposedHold{};holdOutputInterval100ns_=0;holdCapacityDrops_=0;holdToScreenSum_=0;holdToScreenSeconds_=0;
            holdReadoutSum_=0;holdReadoutSeconds_=0;
            sink_.setSyncHold(1);
            veyra::log::info("present-hold",std::format("defaults composedHold={} (OFF unless the test line VEYRA_TEST_RP_COMPOSED_HOLD=1 is set in the environment "
                "or slipstream.ini: a composed path at the panel's own fixed refresh may then be held, sync interval k and the Present phase "
                "locked, kept only when measured trials are better; its window-level delay test cannot yet tell a free hold from a +1 ms "
                "one, PushComposedHold.h; VEYRA_TEST_RP_LEGACY_COMPOSED_HOLD or PACKAGE18 keep it off even with the line)",
                composedHoldSwitch_?1:0));
        }
        startAboveWatch();   // stream "s12-pace" (review 2 MUST 3): the windows-above walk, off this thread
        // Stream "s12-pace" (review 2 SHOULD 2): the probe's pipeline and buffers are made here, outside the paced path.
        if(thumbSwitch_&&!thumbs_){thumbs_=std::make_unique<PushFrameThumb>();if(!thumbs_->create(ctx.device())){thumbs_.reset();thumbSwitch_=false;}}
        // Stream "present" R3: experiment, off unless "1" (read per chain creation).
        {wchar_t v[4]{};blitAheadSwitch_=GetEnvironmentVariableW(L"VEYRA_EXP_RP_PRESENT_BLIT_AHEAD",v,4)==1&&v[0]==L'1';}
        if(blitAheadSwitch_)veyra::log::info("present-path","experiment blitAhead=1 (VEYRA_EXP_RP_PRESENT_BLIT_AHEAD: a ready frame's blit is submitted before its deadline; Present at the deadline)");
        // Stream "s12-pace": experiment, off unless "1"; VEYRA_EXP_RP_PHASE_LOCK_OFFSET_MS (0.2 .. half a refresh, default 1).
        {
            wchar_t v[16]{};
            phaseLockSwitch_=GetEnvironmentVariableW(L"VEYRA_EXP_RP_PHASE_LOCK",v,4)==1&&v[0]==L'1';
            const DWORD n=GetEnvironmentVariableW(L"VEYRA_EXP_RP_PHASE_LOCK_OFFSET_MS",v,16);
            phaseLockOffsetMs_=n>0&&n<16?_wtof(v):kPushPhaseLockDefaultOffsetMs;
            if(!std::isfinite(phaseLockOffsetMs_)||phaseLockOffsetMs_<=0)phaseLockOffsetMs_=kPushPhaseLockDefaultOffsetMs;
            phaseLockRefusalLogged_=nullptr;
            if(phaseLockSwitch_)veyra::log::info("cadence",std::format("experiment phaseLock=1 offsetMs={:.2f} (VEYRA_EXP_RP_PHASE_LOCK: a paced, GPU-ready frame is presented at the last point at or before its deadline that lies the offset after a vblank; never later than the deadline; off with a frozen refresh clock, independent flip, VRR, or an output interval that is not whole refreshes)",phaseLockOffsetMs_));
        }
        if(overlayLegacy_)pushVideoOverlayBoard().stopped();
        static bool named=false;
        if(!named){
            named=true;
            veyra::log::info("present-path",std::format("defaults inPictureOverlay={} reflexOverrunGuard={} (the delay badge and statistics overlay are drawn in the swap chain so the video window keeps one rectangle; "
                "NVIDIA low latency ends when its Sleep keeps running past the capture sample's arrival on a capture card with frame generation; "
                "VEYRA_TEST_RP_LEGACY_VIDEO_OVERLAY=1 / VEYRA_TEST_RP_LEGACY_REFLEX_SLEEP=1, or VEYRA_TEST_RP_LEGACY_PACKAGE14=1 for both, restore Package 14)",
                overlayLegacy_?"rollback":"on",reflexGuardLegacy_?"rollback":"on"));
        }
    }
    if(reuse)veyra::log::info("present-reuse",std::format("retained native swapchain generation={} format={} fg={} output={}x{}; rebinding drained graph descriptors",generation_,unsigned(graph.outputFormat()),graph.fgEnabled(),graph.workWidth(),graph.workHeight()));
    pass_={};rtvs_.Reset();compositeTarget_.Reset();exclusionUiTarget_.Reset();exclusionHudlessTarget_.Reset();
    exclusionUiEnabled_=graph.xessEnabled()&&graph.exclusionEnabled();
    std::vector<uint8_t> vs,ps;
    // The output pool contains both parities of every generated subframe.
    // Comparison references follow it; derive offsets to cover VFG through 8X.
    if(!pipeline::loadShaderBytes("PresentBlit_vs.dxil",vs)||!pipeline::loadShaderBytes("PresentBlit_ps.dxil",ps)||!pass_.create(ctx.device(),vs,ps,pipeline::kOutputPoolSlots+8,graph.outputFormat(),16))return false;
    if(sink_.xess()){
        std::vector<uint8_t> cs;
        if(!pipeline::loadShaderBytes("PresentMotion.dxil",cs)||!presentMotionPass_.create(ctx.device(),cs,4,1,1,16))return false;
        const auto heap=presentMotionPass_.heap->GetCPUDescriptorHandleForHeapStart();
        for(unsigned i=0;i<2;++i){
            presentMotion_[i]=pipeline::makeTexture(ctx.device(),graph.workWidth(),graph.workHeight(),DXGI_FORMAT_R16G16_FLOAT,true);
            if(!presentMotion_[i])return false;
            presentMotion_[i]->SetName(L"Veyra XeSS display motion");
            pipeline::makeSrv(ctx.device(),graph.presentMotion(i),DXGI_FORMAT_R16G16_FLOAT,{heap.ptr+size_t(i*2)*presentMotionPass_.increment});
            pipeline::makeUav(ctx.device(),presentMotion_[i].Get(),DXGI_FORMAT_R16G16_FLOAT,{heap.ptr+size_t(i*2+1)*presentMotionPass_.increment});
        }
    }
    // Field 2026-10-09: HDR application FG flashes on an RTX5090 while the
    // pixel-copy diagnostic does not. This is a compatibility candidate, not
    // proof of a driver defect. Compose separately and copy the actual final
    // image to DXGI; never retain the diagnostic's CPU readback or add sleeps.
    copyEligible_=ctx.adapter().isNvidia&&graph.hdr10Output()&&graph.fgEnabled()&&bool(presentationQueue_);
    // Opening a source never opts the user in or allocates the copy surface.
    // configurePresentation applies the saved global choice on the GPU owner.
    copyBeforePresent_=false;
    D3D12_DESCRIPTOR_HEAP_DESC hd{};hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_RTV;hd.NumDescriptors=6;
    if(FAILED(ctx.device()->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&rtvs_))))return false;
    inc_=ctx.device()->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);if(!refresh(ctx.device()))return false;
    veyra::log::info("present-copy",std::format("enabled={} format={} extent={}x{} (GPU-only final composition; no pixel readback)",copyBeforePresent_,unsigned(graph.outputFormat()),sink_.bufferWidth(),sink_.bufferHeight()));
    for(unsigned i=0;i<pipeline::kOutputPoolSlots;++i)pipeline::makeSrv(ctx.device(),i<2?graph.videoFrameResource(i):graph.generatedFrameResource(i-2),graph.outputFormat(),{pass_.heap->GetCPUDescriptorHandleForHeapStart().ptr+size_t(i)*pass_.increment});
    for(unsigned i=0;i<4;++i)pipeline::makeSrv(ctx.device(),i<2?graph.sourceReference(i):graph.baseReference(i-2),DXGI_FORMAT_R16G16B16A16_FLOAT,{pass_.heap->GetCPUDescriptorHandleForHeapStart().ptr+size_t(i+pipeline::kOutputPoolSlots)*pass_.increment});
    if(exclusionUiEnabled_)for(unsigned i=0;i<2;++i)
        pipeline::makeSrv(ctx.device(),graph.exclusionUi(i),graph.outputFormat(),
            {pass_.heap->GetCPUDescriptorHandleForHeapStart().ptr+size_t(pipeline::kOutputPoolSlots+4+i)*pass_.increment});
    if(exclusionUiEnabled_)for(unsigned i=0;i<2;++i)
        pipeline::makeSrv(ctx.device(),graph.unmaskedVideo(i),graph.outputFormat(),
            {pass_.heap->GetCPUDescriptorHandleForHeapStart().ptr+size_t(pipeline::kOutputPoolSlots+6+i)*pass_.increment});
    if(!reuse)startDisplayState();
    // VEYRA_EXP_PRESENT_VRR_REQUEST: read the driver's VRR state again 3 s into this chain's
    // presentation, so [display-vrr] shows whether VRR is requested/active for it.
    if(!reuse&&vrrRequestSwitch_)vrrConfirmAt_=std::chrono::steady_clock::now()+std::chrono::seconds(3);
    if(!reuse)resetCadenceVrr();
    return true;
}
bool VideoPresenter::prepareGraphChange(){
    if(sink_.xess()){close();return true;}
    if(presentationRing_.initialized()&&!presentationRing_.drainQueue())return false;
    hasPresented_=false;retainedFrame_.reset();prepared_.reset();gpuTimer_.close();
    // Retain metadataSent_: a new graph disabling metadata must clear the
    // hint that is still attached to the retained DXGI chain.
    metadataDirty_=true;metadataAttempt_={};sourceMetadata_={};
    reflex_.close();reflexFrame_=reflexInputFrame_=0;
    return true;
}
bool VideoPresenter::refresh(ID3D12Device* device){
    // ResizeBuffers keeps the swapchain object and may retain its metadata.
    // Request a resend without forgetting an active hint that must be cleared
    // if the user disables metadata immediately after a resize.
    metadataDirty_=true;metadataAttempt_={};
    Microsoft::WRL::ComPtr<ID3D12Resource> bb;
    for(unsigned i=0;i<3;++i){
        bb.Reset();const HRESULT hr=sink_.swapChain()->GetBuffer(i,IID_PPV_ARGS(&bb));
        if(FAILED(hr)){veyra::log::error("present-copy",std::format("GetBuffer index={} hr=0x{:X}",i,unsigned(hr)));return false;}
        device->CreateRenderTargetView(bb.Get(),nullptr,{rtvs_->GetCPUDescriptorHandleForHeapStart().ptr+size_t(i)*inc_});
    }
    if(copyBeforePresent_){
        auto desc=bb->GetDesc();
        if(!compositeTarget_||compositeTarget_->GetDesc().Width!=desc.Width||compositeTarget_->GetDesc().Height!=desc.Height||compositeTarget_->GetDesc().Format!=desc.Format){
            D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_DEFAULT;
            desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            D3D12_CLEAR_VALUE clear{};clear.Format=desc.Format;clear.Color[3]=1;
            Microsoft::WRL::ComPtr<ID3D12Resource> target;
            const HRESULT hr=device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_COMMON,&clear,IID_PPV_ARGS(&target));
            if(FAILED(hr)){
                veyra::log::warn("present-copy",std::format("composition allocation {}x{} format={} hr=0x{:X}; using direct presentation",desc.Width,desc.Height,unsigned(desc.Format),unsigned(hr)));
                compositeTarget_.Reset();copyBeforePresent_=false;
            }else{
                target->SetName(L"Veyra HDR final composition");compositeTarget_=std::move(target);
                const auto allocation=device->GetResourceAllocationInfo(0,1,&desc);
                veyra::log::info("present-copy",std::format("composition allocation {}x{} format={} bytes={} surfaces=1",desc.Width,desc.Height,unsigned(desc.Format),allocation.SizeInBytes));
            }
        }
        if(compositeTarget_)device->CreateRenderTargetView(compositeTarget_.Get(),nullptr,{rtvs_->GetCPUDescriptorHandleForHeapStart().ptr+size_t(3)*inc_});
    }
    if(exclusionUiEnabled_){
        auto desc=bb->GetDesc();
        unsigned index=4;
        for(auto* surface:{std::addressof(exclusionUiTarget_),std::addressof(exclusionHudlessTarget_)}){
            if(!*surface||(*surface)->GetDesc().Width!=desc.Width||
               (*surface)->GetDesc().Height!=desc.Height||(*surface)->GetDesc().Format!=desc.Format){
                D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_DEFAULT;
                desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
                D3D12_CLEAR_VALUE clear{};clear.Format=desc.Format;
                const auto hr=device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,
                    D3D12_RESOURCE_STATE_COMMON,&clear,IID_PPV_ARGS(surface->ReleaseAndGetAddressOf()));
                if(FAILED(hr)){veyra::log::error("exclusion",std::format("XeSS composition allocation hr=0x{:X}",unsigned(hr)));return false;}
            }
            device->CreateRenderTargetView(surface->Get(),nullptr,
                {rtvs_->GetCPUDescriptorHandleForHeapStart().ptr+size_t(index++)*inc_});
        }
    }
    return true;
}
bool VideoPresenter::prepare(gfx::D3D12DeviceContext& ctx,gfx::CommandSlotRing& sharedRing,pipeline::EnhanceGraph& graph,unsigned slot,bool generated,bool referencesValid,int comparison,bool baseReference,float split,pipeline::FrameIdentity identity,PreviewView view,int64_t sourcePts100ns){
    // Stream "present" R3 (VEYRA_EXP_RP_PRESENT_BLIT_AHEAD=1, off by default; engine/PushBlitAhead.h): record and submit this
    // frame's blit now, while its deadline is still ahead, so that present() at the deadline only calls Present. Only the
    // native chain with its own presentation queue; never with XeSS (it owns Present). Idempotent for the same frame.
    if(!sink_.swapChain()||!pushBlitAheadAllowed(blitAheadSwitch_,presentationQueue_!=nullptr,sink_.xess()!=nullptr,capture_&&capture_->capturing())){
        prepared_.reset();   // a consumer that started meanwhile: nothing prepared survives (the present path re-blits)
        return false;
    }
    const PreparedKey key{slot,generated,referencesValid,baseReference,comparison,split,identity,view,sourcePts100ns};
    if(prepared_&&prepared_->first==key)return true;
    // The engine sets the Reflex frame just before present(); none is consumed here (the blit's markers go out with Present).
    const auto reflexFrame=reflexFrame_;reflexFrame_=0;
    preparing_=true;
    const bool ok=present(ctx,sharedRing,graph,slot,generated,referencesValid,comparison,baseReference,split,identity,view,sourcePts100ns,false);
    preparing_=false;reflexFrame_=reflexFrame;
    if(!ok||!prepared_||!(prepared_->first==key)){prepared_.reset();return false;}
    ++blitAheadPrepared_;
    return true;
}
bool VideoPresenter::present(gfx::D3D12DeviceContext& ctx,gfx::CommandSlotRing& sharedRing,pipeline::EnhanceGraph& graph,unsigned slot,bool generated,bool referencesValid,int comparison,bool baseReference,float split,pipeline::FrameIdentity identity,PreviewView view,int64_t sourcePts100ns,bool retainUnchanged) {
    const PreparedKey key{slot,generated,referencesValid,baseReference,comparison,split,identity,view,sourcePts100ns};
    auto& ring=presentationQueue_?presentationRing_:sharedRing;
    if(!preparing_&&prepared_){
        // Stream "present" R3: the frame whose blit was submitted ahead. Present only the same frame, on the same chain, in a
        // window of the same size; anything else re-blits normally into the same back buffer (the prepared blit, never
        // presented, is simply overwritten on the same queue: the back buffer index changes only at Present).
        auto taken=std::move(*prepared_);prepared_.reset();
        RECT client{};GetClientRect(window_,&client);
        const bool changing=GetPropW(window_,L"Veyra.InteractiveMove")||GetPropW(window_,L"Veyra.DpiTransition");
        // A capture consumer that became active after the prepare re-blits too, so it records this frame as it would without
        // the experiment (review S9).
        if(taken.first==key&&!retainUnchanged&&!changing&&!(capture_&&capture_->capturing())&&unsigned(client.right)==taken.second.windowW&&unsigned(client.bottom)==taken.second.windowH&&
           sink_.width()==taken.second.windowW&&sink_.height()==taken.second.windowH&&SUCCEEDED(ctx.device()->GetDeviceRemovedReason())){
            auto& p=taken.second;
            p.reflexFrame=reflexFrame_;reflexFrame_=0;
            // The blit's Reflex markers go out with the Present they belong to (their protocol order: blit, then present).
            reflex_.blitStart(p.reflexFrame);reflex_.blitEnd(p.reflexFrame);
            p.presentStart=p.resizeEnd=p.beginEnd=std::chrono::steady_clock::now();p.slotWaitStart=ring.cpuWaitMilliseconds();p.resized=false;p.ahead=true;
            ++blitAheadUsed_;
            return dxgiPresent(p,ring);
        }
        ++blitAheadDiscarded_;
    }
    const auto reflexFrame=reflexFrame_;reflexFrame_=0;
    auto* fence=presentationFence_?presentationFence_.Get():ctx.fence();
    const auto presentStart=std::chrono::steady_clock::now();
    const auto slotWaitStart=ring.cpuWaitMilliseconds();
    xessFailed_=false;
    RECT rc{};GetClientRect(window_,&rc);if(rc.right<1||rc.bottom<1)return true;
    const auto now=std::chrono::steady_clock::now();
    bool resized=false;
    const auto deferUntil=uint64_t(uintptr_t(GetPropW(window_,L"Veyra.ResizeDeferUntil")));
    if(viewWidth_!=unsigned(rc.right)||viewHeight_!=unsigned(rc.bottom)){
        // 进出全屏 or a resized window during VRR presentation: VRR may start
        // or stop for it, so ask once 3 s after the size settles.
        if(viewWidth_&&vrrSync_)vrrConfirmAt_=now+std::chrono::seconds(3);
        if(viewWidth_)cadenceConfirm_.resized(cadenceNowMs()); // forget the post-present VRR reading, read again in 5 s
        viewWidth_=rc.right;viewHeight_=rc.bottom;xessWasEnabled_=false;
    }
    unsigned targetWidth=rc.right,targetHeight=rc.bottom;
    if(sink_.xess()){
        const auto monitor=MonitorFromWindow(window_,MONITOR_DEFAULTTONEAREST);
        if(monitor!=bufferMonitor_){
            bufferMonitor_=monitor;MONITORINFO info{sizeof(info)};
            if(GetMonitorInfoW(monitor,&info)){monitorWidth_=info.rcMonitor.right-info.rcMonitor.left;monitorHeight_=info.rcMonitor.bottom-info.rcMonitor.top;}
        }
        // Never shrink the provider's working set on ordinary window changes.
        // Grow only when the client or a new display needs more output pixels.
        targetWidth=std::max({targetWidth,sink_.width(),monitorWidth_});
        targetHeight=std::max({targetHeight,sink_.height(),monitorHeight_});
    }
    // The UI keeps pumping messages during the native move loop. Retain and
    // stretch current buffers there instead of repeatedly draining the GPU
    // and rebuilding provider resources at monitor/DPI boundaries.
    const bool windowChanging=GetPropW(window_,L"Veyra.InteractiveMove")||GetPropW(window_,L"Veyra.DpiTransition");
    view=filmPixelAlignedView(window_,rc.right,rc.bottom,graph.workWidth(),graph.workHeight(),view);
    auto hdrBaseline=graph.hdrCurve();
    const auto& metadataBaseline=graph.hdrMetadata();
    const bool needsDisplayPeak=hdrBaseline.enabled||(metadataBaseline.enabled&&
        (metadataBaseline.masteringPeakNits||metadataBaseline.maxCllNits||metadataBaseline.maxFallNits));
    if(graph.hdrOutput()&&needsDisplayPeak&&hdrBaseline.displayPeakNits==0){
        // The panel's own peak from the shared display state: no driver call here
        // (this thread used to build a DXGI factory for it every 2 s).
        const auto monitor=MonitorFromWindow(window_,MONITOR_DEFAULTTONEAREST);
        gfx::PresentSink::DisplayPeakInfo peak{};
        if(displayStates_)if(const auto known=displayStates_->state(monitor))
            peak={known->color.peakNits,known->color.fullFrameNits,known->color.minNits,known->color.peakValid};
        if(peak.valid!=hdrPeakInfo_.valid||peak.peakNits!=hdrPeakInfo_.peakNits)retainedFrame_.reset();
        hdrPeakInfo_=peak;
        if(hdrPeakInfo_.valid)hdrBaseline.displayPeakNits=std::clamp(hdrPeakInfo_.peakNits,100u,10000u);
    }
    HdrCurveSettings hdrCurve;HdrMetadataSettings hdrMetadata;
    resolveHdrTuning(hdrBaseline,graph.hdrMetadata(),hdrCurve,hdrMetadata);
    applyHdrMetadata(graph,hdrMetadata,hdrCurve,identity);
    const RetainedFrame retained{graph.presentationReadyFenceObject(slot,generated),graph.presentationReadyFence(slot,generated),
        slot,unsigned(rc.right),unsigned(rc.bottom),generated,referencesValid,baseReference,IsWindowVisible(window_)!=FALSE,
        comparison,split,view,identity,MonitorFromWindow(window_,MONITOR_DEFAULTTONEAREST),graph.hdrOutput()?hdrCurve:HdrCurveSettings{},
        // Review S2: a paused picture is presented again when the in-picture readouts change (or go away).
        sink_.xess()||overlayLegacy_?0:pushVideoOverlayBoard().version()};
    // Pausing keeps the last flip-model buffer visible. Re-submit only when
    // its producer fence, view, comparison, visibility, monitor or size changes.
    // Deferred resize must keep polling until the actual buffers match.
    if(retainUnchanged&&retained.producer&&retained.fence&&retainedFrame_&&*retainedFrame_==retained&&
        !windowChanging&&targetWidth==sink_.width()&&targetHeight==sink_.height()&&
        SUCCEEDED(ctx.device()->GetDeviceRemovedReason())&&
        !GetEnvironmentVariableW(L"VEYRA_TEST_DISABLE_PAUSED_PRESENT_REUSE",nullptr,0))return true;
    retainedFrame_.reset(); // A failed present never seeds an idle cache.
    if(!windowChanging&&(targetWidth!=sink_.width()||targetHeight!=sink_.height())&&GetTickCount64()>=deferUntil&&now-lastResize_>=std::chrono::milliseconds(100)&&sink_.resizeDue()) {
        resized=true;
        if(!ring.drainQueue())return false;sink_.resize(targetWidth,targetHeight);
        // A capture hook may temporarily retain a DXGI buffer. Keep the old
        // valid buffers and let DXGI scale them until a later resize succeeds.
        if(!sink_.currentBackBuffer()||FAILED(ctx.device()->GetDeviceRemovedReason()))return false;
        if(!refresh(ctx.device()))return false;lastResize_=now;xessWasEnabled_=false;
    }
    const auto resizeEnd=std::chrono::steady_clock::now();
    if(auto* xess=sink_.xess()){
        uint32_t preparedId=0;
        for(auto& work:xessWork_)if(work.id&&work.identity==identity){preparedId=work.id;work.id=0;break;}
        if(!xess->beginFrame(preparedId,identity)){xessFailed_=true;return false;}
    }
    const auto beginEnd=std::chrono::steady_clock::now();
    if(presentationQueue_){
        auto* producerFence=graph.presentationReadyFenceObject(slot,generated);
        if(!producerFence){veyra::log::error("present","missing producer fence");return false;}
        const HRESULT hr=presentationQueue_->Wait(producerFence,graph.presentationReadyFence(slot,generated));
        if(FAILED(hr)){veyra::log::error("present",std::format("producer handoff wait hr=0x{:X}",unsigned(hr)));return false;}
    }
    Status st=Status::Ok;uint32_t commandSlot=0;auto* list=ring.acquireNext(commandSlot,st);if(!list)return false;
    reflex_.blitStart(reflexFrame);
    gpuTimer_.frame(identity.sourceFrameId?identity:pipeline::FrameIdentity{0,0,submittedCount()+1},fence);gpuTimer_.mark(list,diagnostics::GpuStage::Blit);
    uint32_t backBufferIndex=0;
    auto* source=generated?graph.generatedFrameResource(slot):graph.videoFrameResource(slot);auto* bb=sink_.currentBackBuffer(&backBufferIndex);if(!bb)return false;
    auto* renderTarget=copyBeforePresent_?compositeTarget_.Get():bb;
    if(!source||!renderTarget)return false;
    D3D12_RESOURCE_BARRIER barriers[2]{};
    for(auto& b:barriers){b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;b.Transition.StateBefore=D3D12_RESOURCE_STATE_COMMON;b.Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;}
    barriers[0].Transition.pResource=source;barriers[0].Transition.StateAfter=D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    barriers[1].Transition.pResource=renderTarget;barriers[1].Transition.StateAfter=D3D12_RESOURCE_STATE_RENDER_TARGET;list->ResourceBarrier(2,barriers);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv{rtvs_->GetCPUDescriptorHandleForHeapStart().ptr+size_t(copyBeforePresent_?3:backBufferIndex)*inc_};
    const float black[4]={0,0,0,1};list->ClearRenderTargetView(rtv,black,0,nullptr);list->OMSetRenderTargets(1,&rtv,FALSE,nullptr);
    // DXGI stretches the retained buffer while the native workspace unfolds.
    // Compute contain in CURRENT client coordinates, then map back to buffer
    // coordinates so that the onscreen image keeps its aspect throughout.
    const auto [renderW,renderH]=view.renderedSize(float(rc.right),float(rc.bottom),float(graph.workWidth()),float(graph.workHeight()));
    D3D12_VIEWPORT viewport{0,0,float(sink_.bufferWidth()),float(sink_.bufferHeight()),0,1};
    D3D12_RECT rect{0,0,LONG(sink_.bufferWidth()),LONG(sink_.bufferHeight())};list->RSSetViewports(1,&viewport);list->RSSetScissorRects(1,&rect);
    ID3D12DescriptorHeap* heaps[]={pass_.heap.Get()};list->SetDescriptorHeaps(1,heaps);list->SetGraphicsRootSignature(pass_.rootSig.Get());list->SetPipelineState(pass_.pso.Get());
    const float rotationFlags=float(view.quarterTurns()<<6);
    const float samplingFlags=(graph.highQualityPresentation()?2.0f:0.0f)+rotationFlags;
    // PresentBlit uses a contain mapping. Cancel its fit so these dimensions
    // express the exact shared display transform, including stretch/SAR/fill.
    const float inverseFit=1.0f/std::min(float(rc.right)/renderW,float(rc.bottom)/renderH);
    // Custom: static HDR curve. The present blit applies it on absolute nits just
    // before the PQ encode, so it never touches the exported or the graded frame.
    // Main HDR10/FG surfaces already contain PQ BT.2020. Decode only when
    // tuning, then encode back; disabled tuning keeps the original exact blit.
    // Display tuning also applies after RTX Video HDR converted an SDR source.
    const float curveFlag=(hdrCurve.enabled&&graph.hdrOutput())?16.0f:0.0f;
    const float mainFlags=samplingFlags+curveFlag+(curveFlag&&graph.hdr10Output()?36.0f:0.0f);
    // Stream "s12-pace": "Steadier fine detail" (engine/PushDownscale.h), the main picture only (not the comparison half, not
    // interface layers). A visible choice, default off (pref pushSteadyDetail); VEYRA_TEST_RP_LEGACY_PRESENT_DOWNSCALE / PACKAGE16
    // keep it off whatever is chosen. The footprint per source axis goes in dims[14..15] (curve1.zw), never from derivatives.
    const auto shrinkFootprint=pushShrinkFootprint(double(graph.workWidth()),double(graph.workHeight()),renderW,renderH,double(rc.right),double(rc.bottom),
        double(sink_.bufferWidth()),double(sink_.bufferHeight()),view.quarterTurns());
    const PushShrinkKernel shrinkKernel=(downscaleArea_&&pushSteadyDetail())?shrinkKernelChoice_:PushShrinkKernel::Bilinear1;
    const PushTransfer shrinkTransfer=graph.hdr10Output()?PushTransfer::Pq:graph.hdrOutput()?PushTransfer::Linear:PushTransfer::Srgb;
    const float downscaleFlags=float(pushShrinkFlags(shrinkKernel,shrinkTransfer));
    noteShrink(shrinkKernel,shrinkTransfer,shrinkFootprint);
    float dims[16]={renderW,renderH,mainFlags+downscaleFlags,inverseFit,float(rc.right),float(rc.bottom),view.centerX,view.centerY};
    dims[8]=float(hdrCurve.shadowLiftEv100)/100.0f;
    dims[9]=float(hdrCurve.shadowRangeNits);
    dims[10]=float(hdrCurve.midGrayNits);
    dims[11]=float(hdrCurve.highlightStartNits);
    {
        const float peak=hdrCurve.peakCapNits?float(hdrCurve.peakCapNits):1000.0f;
        const float start=float(hdrCurve.highlightStartNits);
        dims[12]=std::max(1.0f,peak-start)*float(hdrCurve.rollOffPercent)/100.0f;
        dims[13]=float(hdrCurve.peakCapNits);
    }
    dims[14]=float(shrinkFootprint.x);dims[15]=float(shrinkFootprint.y);
    list->SetGraphicsRoot32BitConstants(0,16,dims,0);
    list->SetGraphicsRootDescriptorTable(1,{pass_.heap->GetGPUDescriptorHandleForHeapStart().ptr+size_t(slot+(generated?2:0))*pass_.increment});
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);list->DrawInstanced(3,1,0,0);
    bool probeIssued=false;
    const bool observe=probeObserved_&&curveFlag!=0.0f;
    const bool sameScope=probeCurve_==hdrCurve&&probeIdentity_.epoch==identity.epoch&&probeIdentity_.settingsRevision==identity.settingsRevision;
    if(!observe||!sameScope)liveCoverage_={};
    if(probePending_&&pipeline::fenceComplete(fence,probeFenceValue_))publishLiveCoverage(hdrCurve,identity);
    if(!observe)liveCoverage_={};
    const auto probeNow=std::chrono::steady_clock::now();
    if(observe&&!preparing_&&!probePending_&&probeNow>=probeNext_&&!probeFailed_&&ensureCoverageProbe(ctx.device())){
        probeNext_=probeNow+std::chrono::milliseconds(250);
        // One descriptor per outstanding probe; never rewrite it while in flight.
        pipeline::makeSrv(ctx.device(),source,graph.outputFormat(),probePass_.heap->GetCPUDescriptorHandleForHeapStart());
        pipeline::StateTracker state;state.set(source,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        state.transition(list,source,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        state.transition(list,probeStats_.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const auto gpu=probePass_.heap->GetGPUDescriptorHandleForHeapStart();
        const auto cpu=probeCpuViews_->GetCPUDescriptorHandleForHeapStart();
        probePass_.bind(list,dims,gpu.ptr,gpu.ptr+probePass_.increment);
        const UINT zero[4]{};list->ClearUnorderedAccessViewUint({gpu.ptr+probePass_.increment},cpu,probeStats_.Get(),zero,0,nullptr);
        state.uavBarrier(list,probeStats_.Get());list->Dispatch(8,5,1);
        state.transition(list,probeStats_.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyBufferRegion(probeReadback_.Get(),0,probeStats_.Get(),0,kProbeStatsBytes);
        state.transition(list,probeStats_.Get(),D3D12_RESOURCE_STATE_COMMON);
        state.transition(list,source,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        // Restore the present state for comparisons, subtitles and provider work.
        list->SetDescriptorHeaps(1,heaps);list->SetGraphicsRootSignature(pass_.rootSig.Get());list->SetPipelineState(pass_.pso.Get());
        list->SetGraphicsRoot32BitConstants(0,16,dims,0);
        list->SetGraphicsRootDescriptorTable(1,{pass_.heap->GetGPUDescriptorHandleForHeapStart().ptr+size_t(slot+(generated?2:0))*pass_.increment});
        probeCurve_=hdrCurve;probeIdentity_=identity;probeIssued=true;
    }
    if(comparison&&!generated&&referencesValid){
        auto* reference=baseReference?graph.baseReference(slot):graph.sourceReference(slot);
        D3D12_RESOURCE_BARRIER b{};b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;b.Transition.pResource=reference;b.Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;b.Transition.StateBefore=D3D12_RESOURCE_STATE_COMMON;b.Transition.StateAfter=D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;list->ResourceBarrier(1,&b);
        dims[2]=samplingFlags+curveFlag+(graph.hdr10Output()?4:graph.hdrOutput()?0:1)+(graph.videoHdrActive()?8:0);list->SetGraphicsRoot32BitConstants(0,16,dims,0);list->SetGraphicsRootDescriptorTable(1,{pass_.heap->GetGPUDescriptorHandleForHeapStart().ptr+size_t(pipeline::kOutputPoolSlots+slot+(baseReference?2:0))*pass_.increment});
        if(comparison==2)rect.right=LONG(std::clamp((rc.right*.5f+(std::clamp(split,0.0f,1.0f)-view.centerX)*renderW)*sink_.bufferWidth()/rc.right,0.0f,float(sink_.bufferWidth())));list->RSSetScissorRects(1,&rect);list->DrawInstanced(3,1,0,0);
        std::swap(b.Transition.StateBefore,b.Transition.StateAfter);list->ResourceBarrier(1,&b);
        if(veyra::log::verboseFrameLogs())veyra::log::info("comparison",std::format("real-frame source={} epoch={} revision={} reference={} mode={} split={} (same leased frame)",identity.sourceFrameId,identity.epoch,identity.settingsRevision,baseReference?"base":"input",comparison,split));
    }
    for(auto& b:barriers)std::swap(b.Transition.StateBefore,b.Transition.StateAfter);
    if(copyBeforePresent_)barriers[1].Transition.StateAfter=D3D12_RESOURCE_STATE_COPY_SOURCE;
    list->ResourceBarrier(2,barriers);
    if(copyBeforePresent_){
        D3D12_RESOURCE_BARRIER copy{};copy.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        copy.Transition.pResource=bb;copy.Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        copy.Transition.StateBefore=D3D12_RESOURCE_STATE_PRESENT;copy.Transition.StateAfter=D3D12_RESOURCE_STATE_COPY_DEST;
        list->ResourceBarrier(1,&copy);list->CopyResource(bb,renderTarget);
        copy.Transition.StateBefore=D3D12_RESOURCE_STATE_COPY_DEST;copy.Transition.StateAfter=D3D12_RESOURCE_STATE_PRESENT;
        barriers[1].Transition.StateBefore=D3D12_RESOURCE_STATE_COPY_SOURCE;barriers[1].Transition.StateAfter=D3D12_RESOURCE_STATE_COMMON;
        list->ResourceBarrier(1,&barriers[1]);list->ResourceBarrier(1,&copy);
    }
    // Live recording reads the frame here, in this list: the source is back in
    // COMMON, and the consumer fence signalled after this list covers the read.
    bool captureRecorded=false;
    struct CaptureGuard{PresentCapture* capture;bool& recorded;~CaptureGuard(){if(recorded&&capture)capture->discarded();}} captureGuard{capture_,captureRecorded};
    if(capture_){
        const uint32_t hdrMode=graph.hdrOutput()?(graph.hdr10Output()?2u:1u):0u;
        PresentCapture::Frame captured{source,graph.outputFormat(),graph.workWidth(),graph.workHeight(),hdrMode,graph.outputDitherStep(),generated};
        captured.pts100ns=sourcePts100ns>0?sourcePts100ns:0;
        captured.screen=bb;   // in PRESENT (= COMMON) here; read only by the clarity frame capture (PushPipelineProbe)
        captured.presentFine=graph.highQualityPresentation()?1:0;   // the kernel PresentBlit used (samplingFlags bit 2)
        // PushFPS comparison clips: the raw console picture of this real frame, when kept.
        if(!generated&&referencesValid){captured.raw=graph.sourceReference(slot);captured.rawSdrInHdr=graph.videoHdrActive();}
        captureRecorded=capture_->record(list,captured);
    }
    // Interpolation region for the XeSS present-sink FG backend.
    // It must follow the PresentBlit view mapping (contain * zoom, view
    // center) rather than assuming the default centered view: the previous
    // exact `view == PreviewView{}` guard disabled generation forever after
    // any wheel zoom or drag, even when the user zoomed back out. The rect is
    // clipped to the window and aligned to even coordinates for the providers.
    const RECT fgRect=presentationRegion(graph.workWidth(),graph.workHeight(),rc.right,rc.bottom,sink_.bufferWidth(),sink_.bufferHeight(),view);
    const bool regionVisible=fgRect.right>fgRect.left&&fgRect.bottom>fgRect.top;
    if(auto* xess=sink_.xess()){
        if(GetEnvironmentVariableW(L"VEYRA_TEST_XESS_PRESENT_FAILURE",nullptr,0)>0){
            veyra::log::warn("backend-test","Injected XeSS tagging failure with recorded commands");xessFailed_=true;return false;
        }
        // A history break is not a user disable: the graph supplies initialized
        // zero motion in this case. Keep the current color in XeSS history so
        // the next continuous frame can interpolate without another warmup.
        const bool enabled=regionVisible&&!generated&&!comparison&&graph.presentMotion(slot)&&graph.presentDepth()&&identity.sourceFrameId!=lastXessIdentity_.sourceFrameId&&!xessGenerationSuppressed_;
        const bool reset=!graph.presentMotionValid(slot)||!xessWasEnabled_||identity.epoch!=lastXessIdentity_.epoch||identity.settingsRevision!=lastXessIdentity_.settingsRevision||graph.motionPreviousSource(slot)!=lastXessIdentity_.sourceFrameId||view.quarterTurns()!=previousXessView_.quarterTurns();
        // frameRenderTime is the provider's only independent period estimate on
        // non-Intel GPUs. Feeding present-to-present time back would include the
        // provider's own wait and lengthen the next burst (measured 2026-09-21).
        // Zero makes it infer the period from observed presents, which under
        // load fed the owner-thread Present block back into the burst spacing
        // (8.5 ms in-burst at 4X against a 16.67 ms source, review 2026-09-22).
        // Supply the real consecutive source PTS delta instead: only with valid
        // history, an identity that advanced by exactly one, increasing PTS and
        // a plausible range. Resets, skips and repeats keep zero.
        // VEYRA_DISABLE_XESS_SOURCE_TIMING restores the old zero for A/B runs.
        float elapsed=0.0f;
        static const bool sourceTiming=GetEnvironmentVariableW(L"VEYRA_DISABLE_XESS_SOURCE_TIMING",nullptr,0)==0;
        // Identity may advance by more than one across a bounded preview
        // skip (history kept); the interval the provider must bridge is then
        // the real PTS delta of the two presented sources, not zero.
        if(sourceTiming&&!reset&&lastXessPts100ns_>=0&&sourcePts100ns>lastXessPts100ns_&&
           identity.sourceFrameId>lastXessIdentity_.sourceFrameId){
            const auto delta=double(sourcePts100ns-lastXessPts100ns_)/10000;
            if(delta>=0.125&&delta<500)elapsed=float(delta);
        }
        auto* motion=graph.presentMotion(slot);
        auto* depth=graph.presentDepth();
        if(enabled){
            // Stable full-buffer interpolation avoids provider letterbox
            // reallocations. Guidance must follow the same displayed domain.
            auto* mapped=presentMotion_[slot].Get();
            pipeline::StateTracker states;
            states.transition(list,motion,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            states.transition(list,mapped,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            const auto previous=reset?view:previousXessView_;
            const auto [prevRenderW,prevRenderH]=previous.renderedSize(float(reset?rc.right:previousXessWidth_),float(reset?rc.bottom:previousXessHeight_),float(graph.workWidth()),float(graph.workHeight()));
            const float mapping[16]={float(graph.workWidth()),float(graph.workHeight()),float(rc.right),float(rc.bottom),
                renderW,view.centerX,view.centerY,reset?1.0f:0.0f,
                renderH,previous.centerX,previous.centerY,float(view.quarterTurns()),
                float(reset?rc.right:previousXessWidth_),float(reset?rc.bottom:previousXessHeight_),prevRenderW,prevRenderH};
            const auto heap=presentMotionPass_.heap->GetGPUDescriptorHandleForHeapStart().ptr;
            presentMotionPass_.bind(list,mapping,heap+size_t(slot*2)*presentMotionPass_.increment,heap+size_t(slot*2+1)*presentMotionPass_.increment);
            list->Dispatch((graph.workWidth()+7)/8,(graph.workHeight()+7)/8,1);
            states.transition(list,mapped,D3D12_RESOURCE_STATE_COMMON);
            states.transition(list,motion,D3D12_RESOURCE_STATE_COMMON);
            // No graph work or resource reuse may occur between tagging and
            // Present. XeSS transitions from/to COMMON on this same queue.
            // This timer covers application commands, not provider execution.
            gpuTimer_.mark(list,diagnostics::GpuStage::FgBatch);
            const RECT fullBuffer{0,0,LONG(sink_.bufferWidth()),LONG(sink_.bufferHeight())};
            ID3D12Resource* ui=nullptr;
            ID3D12Resource* hudless=nullptr;
            if(exclusionUiEnabled_){
                ui=exclusionUiTarget_.Get();
                auto* sourceUi=graph.exclusionUi(slot);
                pipeline::StateTracker uiState;
                uiState.transition(list,sourceUi,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                uiState.transition(list,ui,D3D12_RESOURCE_STATE_RENDER_TARGET);
                const D3D12_CPU_DESCRIPTOR_HANDLE uiRtv{rtvs_->GetCPUDescriptorHandleForHeapStart().ptr+size_t(4)*inc_};
                const float transparent[4]{};
                list->ClearRenderTargetView(uiRtv,transparent,0,nullptr);
                list->OMSetRenderTargets(1,&uiRtv,FALSE,nullptr);
                const D3D12_RECT all{0,0,LONG(sink_.bufferWidth()),LONG(sink_.bufferHeight())};
                list->RSSetScissorRects(1,&all);
                list->SetDescriptorHeaps(1,heaps);
                list->SetGraphicsRootSignature(pass_.rootSig.Get());list->SetPipelineState(pass_.pso.Get());
                auto uiDims=std::to_array(dims);uiDims[2]=mainFlags+256.f;
                list->SetGraphicsRoot32BitConstants(0,16,uiDims.data(),0);
                list->SetGraphicsRootDescriptorTable(1,{pass_.heap->GetGPUDescriptorHandleForHeapStart().ptr+
                    size_t(pipeline::kOutputPoolSlots+4+slot)*pass_.increment});
                list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                list->DrawInstanced(3,1,0,0);
                uiState.transition(list,sourceUi,D3D12_RESOURCE_STATE_COMMON);
                uiState.transition(list,ui,D3D12_RESOURCE_STATE_COMMON);
                hudless=exclusionHudlessTarget_.Get();
                auto* sourceHudless=graph.unmaskedVideo(slot);
                uiState.transition(list,sourceHudless,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                uiState.transition(list,hudless,D3D12_RESOURCE_STATE_RENDER_TARGET);
                const D3D12_CPU_DESCRIPTOR_HANDLE hudlessRtv{rtvs_->GetCPUDescriptorHandleForHeapStart().ptr+size_t(5)*inc_};
                list->ClearRenderTargetView(hudlessRtv,black,0,nullptr);
                list->OMSetRenderTargets(1,&hudlessRtv,FALSE,nullptr);
                list->SetGraphicsRoot32BitConstants(0,16,dims,0);
                list->SetGraphicsRootDescriptorTable(1,{pass_.heap->GetGPUDescriptorHandleForHeapStart().ptr+
                    size_t(pipeline::kOutputPoolSlots+6+slot)*pass_.increment});
                list->DrawInstanced(3,1,0,0);
                uiState.transition(list,sourceHudless,D3D12_RESOURCE_STATE_COMMON);
                uiState.transition(list,hudless,D3D12_RESOURCE_STATE_COMMON);
            }
            if(!xess->tag(list,bb,mapped,depth,fullBuffer,true,reset,elapsed,ui,hudless)){xessFailed_=true;return false;}
            gpuTimer_.mark(list,diagnostics::GpuStage::FgBatch,true);
        }else if(!xess->tag(list,bb,motion,depth,fgRect,false,reset,elapsed)){xessFailed_=true;return false;}
        // A present that carried no NEW source frame is a repeat, not a
        // discontinuity: the provider's history is still valid, there is just
        // nothing new to interpolate from. Clearing the flag on a repeat made
        // the very next frame set reset=1, so under load the provider re-warmed
        // at the repeat rate - which is the XeSS flicker users reported
        // (2026-09-22). Only a real gap invalidates the history.
        const bool xessRepeatOnly=identity.sourceFrameId==lastXessIdentity_.sourceFrameId;
        lastXessFrame_=now;xessWasEnabled_=enabled||(xessWasEnabled_&&xessRepeatOnly);
        if(!xessRepeatOnly)lastXessIdentity_=identity;else lastXessIdentity_.epoch=identity.epoch,lastXessIdentity_.settingsRevision=identity.settingsRevision;
        if(enabled)lastXessPts100ns_=sourcePts100ns;
        previousXessView_=view;previousXessWidth_=rc.right;previousXessHeight_=rc.bottom;
    }


    // Stream "present" R1: the interface items drawn in the picture (delay badge, statistics overlay), blended last: after
    // the picture, after the comparison half and after the capture hook above, so recordings, comparison clips, streams and
    // the clarity probe (captured.screen) never contain them. XeSS owns its Present and gets none (the QML items stay cut out).
    bool overlayUploaded=false,overlayDrew=false;
    if(!sink_.xess()&&!overlayLegacy_)recordOverlay(ctx.device(),list,graph,bb,backBufferIndex,unsigned(rc.right),unsigned(rc.bottom),overlayUploaded,overlayDrew);
    overlayDrawing_=overlayDrew;   // what this frame carries; acknowledged to the UI only once it is presented (dxgiPresent)
    // Stream "s12-pace" frame probe (review 2 SHOULD 1): the thumbnail of this frame at the end of its own blit list, inside the
    // Blit stage's timer; covered by the same fence as the blit (presentationValues_). Not while a blit is prepared ahead.
    bool thumbRecorded=false;
    if(thumbs_&&thumbSwitch_&&presentationQueue_&&!sink_.xess()&&!preparing_&&thumbs_->hasRoom()&&PushFrameThumb::readableFormat(graph.outputFormat()))
        thumbRecorded=thumbs_->record(ctx.device(),list,source,graph.outputFormat(),thumbSequence_+1,generated,probeSubframe_,probeGroupFrames_);
    gpuTimer_.mark(list,diagnostics::GpuStage::Blit,true);gpuTimer_.resolve(list);
    if(!ring.submitAndSignal(commandSlot)){if(thumbRecorded)thumbs_->discarded();return false;}gpuTimer_.submitted(ring.lastSignaledValue());
    if(thumbRecorded)thumbs_->submitted(fence,ring.lastSignaledValue());
    overlay_.submitted(fence,ring.lastSignaledValue(),overlayUploaded,overlayDrew);
    reflex_.blitEnd(reflexFrame);
    if(captureRecorded){captureRecorded=false;capture_->submitted(fence,ring.lastSignaledValue());}
    if(probeIssued){probePending_=true;probeFenceValue_=ring.lastSignaledValue();}
    // Custom: collect the previous probe as soon as the GPU reports it complete.
    // GetCompletedValue is a plain read, so presentation never waits here.
    if(probePending_&&probeReadback_&&pipeline::fenceComplete(fence,probeFenceValue_))
        publishLiveCoverage(hdrCurve,identity);lastBuffer_=backBufferIndex;hasPresented_=true;
    // Cadence VRR reading (PushVrrConfirmSchedule): one forced driver read 5 s after this chain's first present,
    // one more at about 15 s while VRR reads not enabled; display worker, off this path. Once per chain.
    cadenceConfirm_.firstPresent(double(std::chrono::duration_cast<std::chrono::nanoseconds>(presentStart.time_since_epoch()).count())/1e6);
    if(presentationQueue_)graph.presentationSubmitted(slot,fence,ring.lastSignaledValue());
    // Stream "present" R3 (VEYRA_EXP_RP_PRESENT_BLIT_AHEAD): prepare() stops here; the frame's blit is submitted and its
    // back buffer holds it until present() is called for the same frame at its deadline (or another frame replaces it).
    PendingPresent pending{reflexFrame,generated,presentStart,resizeEnd,beginEnd,slotWaitStart,identity,resized,unsigned(rc.right),unsigned(rc.bottom),retained,false,
        overlayDrew?overlay_.pictureVersion():0};
    if(preparing_){prepared_.emplace(key,pending);return true;}
    return dxgiPresent(pending,ring);
}

// Stream "s12-pace": one [present-path] line when "Steadier fine detail" changes state or the footprint changes by 0.01 or more,
// so [fg-health] gpu_blit can be compared with the choice on and off.
void VideoPresenter::noteShrink(PushShrinkKernel kernel,PushTransfer transfer,PushShrinkFootprint footprint){
    const ShrinkLogged now{int(kernel),int(transfer),int(std::lround(footprint.x*100)),int(std::lround(footprint.y*100))};
    if(now.kernel==shrinkLogged_.kernel&&now.transfer==shrinkLogged_.transfer&&now.fx100==shrinkLogged_.fx100&&now.fy100==shrinkLogged_.fy100)return;
    shrinkLogged_=now;
    const bool active=kernel!=PushShrinkKernel::Bilinear1&&pushShrinkApplies(kernel,std::max(footprint.x,footprint.y));
    veyra::log::info("present-path",std::format("shrink={} transfer={} footprint={:.2f}x{:.2f} active={} choice={} allowed={} (\"Steadier fine detail\": "
        "per-texel decode and exact box weights when the picture shrinks; package16 = one bilinear tap on the codes; compare [fg-health] gpu_blit before and after this line)",
        kernel==PushShrinkKernel::AreaSharp?"area+sharpen":kernel==PushShrinkKernel::Area?"area":"package16",
        transfer==PushTransfer::Pq?"pq":transfer==PushTransfer::Srgb?"srgb":"linear",footprint.x,footprint.y,active?1:0,pushSteadyDetail()?1:0,downscaleArea_?1:0));
}

bool VideoPresenter::dxgiPresent(PendingPresent& p,gfx::CommandSlotRing& ring){
    Status st=Status::Ok;
    const auto dxgiStart=std::chrono::steady_clock::now();
    lastPresentCallHost100ns_=std::chrono::duration_cast<std::chrono::nanoseconds>(dxgiStart.time_since_epoch()).count()/100;
    reflex_.presentStart(p.reflexFrame,p.generated);
    applyComposedHold();   // Package 19 B1: the sync interval of this Present (1 unless the hold's trial or hold runs)
    const bool presented=sink_.present(st);
    reflex_.presentEnd(p.reflexFrame,p.generated);
    // Stream "present" R1: the UI learns that an item's picture is on screen only from a frame that was really presented
    // (review: a prepared frame that is thrown away must not count; N2: after Present, not at the blit's submission).
    if(presented&&p.overlayVersion)pushVideoOverlayBoard().drawn(p.overlayVersion,std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    if(cadence_&&presented)cadence_->presented(double(lastPresentCallHost100ns_)/10000,p.generated); // STATS only
    if(liveCadence_&&presented){
        // The interface's FPS readout (PushCadence.h PushLiveCadence): once a second, what reaches the screen (INFERRED from our Present calls and the sync rule) and
        // how evenly. One store per present; the once-a-second summary sorts at most a second of intervals.
        liveCadence_->presented(double(lastPresentCallHost100ns_)/10000,p.generated);
        if(lastPresentReturnHost100ns_>=nextLiveCadence100ns_){
            nextLiveCadence100ns_=lastPresentReturnHost100ns_+10000000;
            const auto grid=sink_.refreshGrid();
            const double hz=refreshHz_>=1.0?refreshHz_:grid.period100ns>0?1e7/grid.period100ns:0.0;
            // Closed at this present's call time, which starts the next window (exact rate, review 03:19).
            const double nowMs=double(lastPresentCallHost100ns_)/10000;
            pushLiveCadenceBoard().publish(pushLiveCadenceFrom(liveCadence_->takeAtLastPresent(hz,cadenceVrr(),
                grid.period100ns>0?double(grid.lastVblank100ns)/10000:-1.0),sink_.presentSyncInterval(),nowMs));
        }
    }
    const auto presentEnd=std::chrono::steady_clock::now();
    lastPresentReturnHost100ns_=std::chrono::duration_cast<std::chrono::nanoseconds>(presentEnd.time_since_epoch()).count()/100;
    // Stream "present" R2: every Present call for [fg-health]; the display path's facts for [present-path] (on change).
    if(presented)pushFgHealth().presented(lastPresentCallHost100ns_,p.generated);
    if(presented)++thumbSequence_;   // stream "s12-pace": every Present has a number; one not probed leaves a gap
    if(presented)observeOnScreen(p.generated);   // stream "s12-pace": [cadence]
    frameDeadline100ns_=0;   // Package 20: one deadline per Present, never carried to another
    watchPresentPath(lastPresentReturnHost100ns_,p.windowW,p.windowH);
    const auto ms=[](auto d){return std::chrono::duration<double,std::milli>(d).count();};
    const bool slow=ms(presentEnd-p.presentStart)>=80.0;
    if(slow||presentEnd>=nextCostLog_){
        nextCostLog_=presentEnd+std::chrono::seconds(1);
        // Display-side sample (F4, review 2026-09-22): which submissions the
        // display actually scanned out. This is still not a photon measurement.
        static const bool displayStats=GetEnvironmentVariableW(L"VEYRA_TEST_NO_DISPLAY_STATS",nullptr,0)==0;
        const auto stats=displayStats?sink_.sampleFrameStatistics():gfx::PresentSink::FrameStatisticsDelta{};
        if(stats.supported)veyra::log::info("display-stats",std::format("refreshHz={:.3f} presentCalls={} dxgiPresentCount={} refreshes={} presentRefreshDelta={} presentsAhead={} backend={} (DXGI GetFrameStatistics delta over ~1s. These counters CANNOT tell how many frames the panel actually showed: with vsync off and tearing allowed, dxgiPresentCount tracks completed Present calls, and both refresh counters just advance with the monitor. presentsAhead = submitted presents after the last shown one at the sample: the display queue under VSync; with Automatic Present(0,0) it includes frames a newer one replaces; -1 unavailable. Measuring scanout needs PresentMon. XeSS generated presents are provider-internal.)",sink_.displayRefreshHz(),stats.presents,stats.displayed,stats.refreshes,stats.displayedRefresh,stats.ahead,sink_.xess()?"XeSS":"DXGI"));
        else if(FAILED(stats.result))veyra::log::info("display-stats",std::format("unavailable hr=0x{:X} backend={}",unsigned(stats.result),sink_.xess()?"XeSS":"DXGI"));
        if(displayStats){   // stream "s10-display" (PushDisplayPath.h): every dated Present -> vblank into [fg-health], before the summary clears them
            const auto grid=sink_.refreshGrid();
            const double periodMs=grid.period100ns>0?grid.period100ns/10000:refreshHz_>=1.0?1000.0/refreshHz_:0.0;
            for(const double v:sink_.pendingDisplayLatencyMs())pushFgHealth().toScreen(v,periodMs);
        }
        const auto scanout=displayStats?sink_.takeDisplayLatency():gfx::PresentSink::DisplayLatencySummary{};
        if(scanout.samples){holdToScreenSum_+=scanout.p50Ms;++holdToScreenSeconds_;}   // Package 19 B1: the window's way to the screen
        if(displayStats)pushToScreenBoard().publish(scanout.p50Ms,scanout.p95Ms,scanout.samples,double(std::chrono::duration_cast<std::chrono::milliseconds>(presentEnd.time_since_epoch()).count()));
        if(scanout.samples||scanout.compositionMode>=0)veyra::log::info("display-latency",std::format("presentToScanoutP50Ms={:.3f} presentToScanoutP95Ms={:.3f} presentToScanoutMaxMs={:.3f} samples={} replacedAtLeast={} compositionMode={} refreshHz={:.3f} (DXGI frame statistics: Present call to the vblank that showed it, VSync and Automatic DXGI presents; Automatic dates only frames named as shown; compositionMode 0 composed 1 overlay 2 none 3 failure -1 unknown; not a photon measurement)",scanout.p50Ms,scanout.p95Ms,scanout.maxMs,scanout.samples,scanout.replacedAtLeast,scanout.compositionMode,sink_.displayRefreshHz()));
        const auto& timing=sink_.lastPresentTiming();
        veyra::log::info("present-cost",std::format("blitAhead={} generated={} totalMs={:.3f} recordSubmitMs={:.3f} slotWaitMs={:.3f} dxgiMs={:.3f} slow={} source={} epoch={} backend={} resized={} resizeMs={:.3f} beginMs={:.3f} commandsMs={:.3f} beforeMs={:.3f} presentCallMs={:.3f} bufferMs={:.3f} afterMs={:.3f} hr=0x{:X}",p.ahead?1:0,p.generated,
            std::chrono::duration<double,std::milli>(presentEnd-p.presentStart).count(),
            std::chrono::duration<double,std::milli>(dxgiStart-p.presentStart).count(),ring.cpuWaitMilliseconds()-p.slotWaitStart,
            ms(presentEnd-dxgiStart),slow,p.identity.sourceFrameId,p.identity.epoch,sink_.xess()?"XeSS":"DXGI",p.resized,
            ms(p.resizeEnd-p.presentStart),ms(p.beginEnd-p.resizeEnd),ms(dxgiStart-p.beginEnd),timing.beforeMs,timing.callMs,timing.bufferMs,timing.afterMs,unsigned(timing.result)));
    }
    xessFailed_=sink_.xessFailed();if(presented)retainedFrame_=p.retained;return presented;
}
// Stream "s12-pace" (engine/PushOnScreenCadence.h): feeds the frame-statistics reading taken before this Present and the
// Present itself into the on-screen window; every 10 s one [cadence] line and the interface's board. O(1) per present.
void VideoPresenter::observeOnScreen(bool generated){
    if(sink_.xess())return;
    const auto& reading=sink_.lastStatistics();
    if(reading.valid)onScreen_.statistics(reading.presentCount,reading.presentRefreshCount,reading.syncRefreshCount,double(reading.sync100ns)/10000);
    lastReading100ns_=lastPresentCallHost100ns_;
    const auto grid=sink_.refreshGrid();
    const double callMs=double(lastPresentCallHost100ns_)/10000;
    onScreen_.presented(sink_.lastDatedPresentId(),generated,callMs,grid.period100ns>0?double(grid.lastVblank100ns)/10000:-1.0,grid.period100ns/10000,
                        frameDeadline100ns_>0?double(frameDeadline100ns_)/10000:-1.0);   // Package 20: [cadence] frameDelay*
    frameDeadline100ns_=0;
    if(thumbs_)thumbs_->collect([&](uint64_t sequence,bool frameGenerated,unsigned subframe,unsigned groupFrames,const float* thumb){frameGroups_.frame(sequence,frameGenerated,subframe,groupFrames,thumb);});
    if(!onScreen_.due(callMs))return;
    lastOnScreen_=onScreen_.take(callMs);
    if(thumbs_&&thumbs_->ready())veyra::log::info("frame-probe",formatPushFrameProbe(frameProbe_.take()));
    PushCadenceContext context;
    const auto& d=sleepStatus_;
    context.directPath=d.known?(d.fullscreenIFlip?1:0):-1;
    context.driverVrr=d.known?(d.fsVrr?1:0):-1;
    context.foreground=foreground_;
    context.reflex=reflex_.active()?1:0;
    context.lock=phaseLockSwitch_?1:0;
    context.syncInterval=sink_.presentSyncInterval();
    judgeComposedHold(lastOnScreen_,context,callMs);   // Package 19 B1: decided before the line, which shows the state it left
    context.hold=PushComposedHold::name(composedHold_.state());context.holdSync=composedHold_.syncInterval();
    context.holdTrials=composedHold_.trials();context.holdKept=composedHold_.kept();context.holdBackoffs=composedHold_.backoffs();context.otherCapMs=otherMarginCapMs_;
    veyra::log::info("cadence",formatPushCadence(lastOnScreen_,context));
    pushOnScreenBoard().publish(pushCadencePathCode(lastOnScreen_,context),lastOnScreen_.k,lastOnScreen_.evenPctMin,lastOnScreen_.evenPctMax,lastOnScreen_.spacingEvenPct,
        context.directPath==1&&context.driverVrr==1&&context.foreground==1,callMs);
}
bool VideoPresenter::refreshFollowsFrames()const{
    if(sink_.xess()||sink_.presentTearing()||!(refreshHz_>=1.0))return false;
    if(onScreen_.clockStillNow()||lastOnScreen_.clockFrozen)return true;
    // His Package 19 log in front: [cadence] periodMs 7.5-13.8 ms on a 179.952 Hz panel (5.557 ms); behind (composed): 5.557.
    const double period=double(sink_.refreshGrid().period100ns),nominal=1e7/refreshHz_;
    return period>1.25*nominal;
}
int64_t VideoPresenter::statisticsReadingDue()const{
    if(!statsReadings_||!hasPresented_||sink_.xess()||!lastReading100ns_)return 0;
    // Review 3 SHOULD 2: no extra reading where it cannot date anything: a frozen refresh clock (independent flip / VRR) or
    // tearing Presents.
    if(sink_.presentTearing()||onScreen_.clockStillNow()||lastOnScreen_.clockFrozen)return 0;
    const auto grid=sink_.refreshGrid();
    return grid.period100ns>0?lastReading100ns_+int64_t(grid.period100ns):0;
}
void VideoPresenter::sampleStatistics(int64_t now100ns){
    if(!statsReadings_||sink_.xess())return;
    const auto start=std::chrono::steady_clock::now();
    const auto reading=sink_.readStatistics();
    lastReading100ns_=now100ns;
    if(reading.valid)onScreen_.statistics(reading.presentCount,reading.presentRefreshCount,reading.syncRefreshCount,double(reading.sync100ns)/10000);
    onScreen_.extraReading(std::chrono::duration<double,std::micro>(std::chrono::steady_clock::now()-start).count());
}
int64_t VideoPresenter::phaseLockDue(int64_t deadline100ns,int64_t now100ns,double outputInterval100ns){
    if(!phaseLockSwitch_&&composedHold_.lock()){
        // Package 19 B1: the hold's lock. The hold itself checked this Present's path (PushComposedHold.h); only a fresh
        // vblank clock is needed here. Never later than the deadline (pushPhaseLockDue).
        const auto hold=sink_.refreshGrid();
        if(!(hold.period100ns>0)||hold.lastVblank100ns<=0||now100ns-hold.lastVblank100ns>kPushPhaseLockMaxGridAge100ns)return deadline100ns;
        const auto due=pushPhaseLockDue(deadline100ns,now100ns,hold.lastVblank100ns,hold.period100ns,pushPhaseLockOffset100ns(PushComposedHold::kOffsetMs,hold.period100ns));
        if(due.missed&&deadline100ns!=phaseLockCounted_){onScreen_.phaseLockMissed();phaseLockCounted_=deadline100ns;}
        return due.due100ns;
    }
    if(!phaseLockSwitch_)return deadline100ns;
    const auto grid=sink_.refreshGrid();
    PushPhaseLockInputs in;
    in.switchOn=true;
    in.clockFrozen=onScreen_.clockStillNow()||lastOnScreen_.clockFrozen;   // review 1 MUST 2: the last reading, not only the 10 s window
    in.directFlip=sleepStatus_.known&&sleepStatus_.fullscreenIFlip;
    in.vrrActive=vrr_.enabled||(sleepStatus_.known&&sleepStatus_.fsVrr);
    in.now100ns=now100ns;in.lastVblank100ns=grid.lastVblank100ns;in.period100ns=grid.period100ns;in.outputInterval100ns=outputInterval100ns;
    const char* refusal=pushPhaseLockRefusal(in);
    if(refusal!=phaseLockRefusalLogged_){
        phaseLockRefusalLogged_=refusal;
        veyra::log::info("cadence",std::format("phaseLock state={} (VEYRA_EXP_RP_PHASE_LOCK; logged when it changes)",refusal?refusal:"applies"));
    }
    if(refusal)return deadline100ns;
    const auto due=pushPhaseLockDue(deadline100ns,now100ns,grid.lastVblank100ns,grid.period100ns,pushPhaseLockOffset100ns(phaseLockOffsetMs_,grid.period100ns));
    // Review 1 MUST 2: a move is counted at the Present itself (phaseLockPresented); here only a passed slot, once per frame.
    if(due.missed&&deadline100ns!=phaseLockCounted_){onScreen_.phaseLockMissed();phaseLockCounted_=deadline100ns;}
    return due.due100ns;
}
// Package 19 (stream "s14-present", B1; engine/PushComposedHold.h): what the next Present asks Windows for. Only a composed
// path at the panel's own fixed refresh, with a whole number of refreshes per frame, can be held; everything else (VRR,
// independent flip, Automatic, tearing, XeSS) presents with sync interval 1 as in Package 18.
void VideoPresenter::applyComposedHold(){
    if(!composedHoldSwitch_||sink_.xess()){sink_.setSyncHold(1);return;}
    PushComposedHoldReading r;
    r.switchOn=true;
    r.vsync=sink_.vsyncEnabled()&&!sink_.presentTearing();
    r.period100ns=sink_.measuredRefreshPeriod100ns();
    r.nominalPeriod100ns=refreshHz_>=1.0?1e7/refreshHz_:0.0;
    r.outputInterval100ns=holdOutputInterval100ns_;
    r.clockStill=onScreen_.clockStillNow();
    r.directFlip=sleepStatus_.known&&sleepStatus_.fullscreenIFlip;
    r.driverVrr=sleepStatus_.known&&sleepStatus_.fsVrr;
    const double nowMs=double(lastPresentCallHost100ns_)/10000;
    const auto before=composedHold_.state();
    // Review 1 S3: while the hold is not off, the foreground flag is read on every Present (the 250 ms watch is too slow).
    if(before!=PushComposedHold::State::Off&&window_){const HWND root=GetAncestor(window_,GA_ROOT);foreground_=root&&GetForegroundWindow()==root?1:0;}
    sink_.setSyncHold(composedHold_.present(pushComposedHoldRefreshes(r),foreground_,holdCovers_,nowMs));
    if(composedHold_.state()!=before)
        veyra::log::info("present-hold",std::format("state={} reason={} syncInterval={} foreground={} coversMonitor={} periodMs={:.3f} nominalMs={:.3f} backoffUntilS={:.0f} (left at once: PushComposedHold.h)",
            PushComposedHold::name(composedHold_.state()),composedHold_.reason(),sink_.presentSyncInterval(),foreground_,holdCovers_,r.period100ns/10000,
            r.nominalPeriod100ns/10000,composedHold_.state()==PushComposedHold::State::Backoff?(composedHold_.backoffUntilMs()-nowMs)/1000:0.0));
}
// Every [cadence] window: the hold judges the window just measured (baseline, trial or hold) and decides the next one.
void VideoPresenter::judgeComposedHold(const PushOnScreenCadence::Summary& s,const PushCadenceContext& c,double nowMs){
    const uint64_t drops=holdCapacityDrops_;
    const double toScreen=holdToScreenSeconds_?holdToScreenSum_/holdToScreenSeconds_:-1.0;
    const double readout=holdReadoutSeconds_?holdReadoutSum_/holdReadoutSeconds_:-1.0;
    holdCapacityDrops_=0;holdToScreenSum_=0;holdToScreenSeconds_=0;holdReadoutSum_=0;holdReadoutSeconds_=0;
    if(!composedHoldSwitch_)return;
    const double nominalMs=refreshHz_>=1.0?1000.0/refreshHz_:0.0;
    PushComposedHoldWindow w;
    w.composedFixed=std::string_view(pushCadencePath(s,c))=="composed"&&!s.clockFrozen&&nominalMs>0&&s.periodMs>0&&
                    std::abs(s.periodMs-nominalMs)<=0.02*nominalMs&&s.k>=2;
    w.k=s.k;w.evenPctMin=s.evenPctMin;w.evenPctMax=s.evenPctMax;w.coveredPct=s.coveredPct;
    w.waits=s.capacityWaits;w.drops=drops;w.toScreenP50Ms=toScreen;w.readoutMs=readout;
    // Package 20 (stream "s15-time"): the per-frame delay judges the trial when the window dated enough frames (at least 100 of
    // about 900 at 90 FPS; [cadence] frameDelaySamples).
    w.frameDelayMs=s.frameDelaySamples>=100?s.frameDelayMeanMs:kPushNoFrameDelay;
    const auto before=composedHold_.state();
    if(!composedHold_.window(w,nowMs))return;
    const auto b=composedHold_.baseline();
    const auto& t=before==PushComposedHold::State::Trial?composedHold_.trial():composedHold_.last();
    veyra::log::info("present-hold",std::format(
        "state={} from={} reason={} syncInterval={} k={} windowEvenPct={:.1f}..{:.1f} baselineEvenMid={:.1f} measuredEvenMid={:.1f} baselineWaits={} "
        "measuredWaits={} baselineDrops={} measuredDrops={} baselineToScreenP50Ms={:.2f} measuredToScreenP50Ms={:.2f} baselineReadoutMs={:.2f} "
        "measuredReadoutMs={:.2f} baselineCaptureToScreenMs={:.2f} measuredCaptureToScreenMs={:.2f} addedMs={:.2f} trials={} kept={} backoffs={} "
        "backoffUntilS={:.0f} foreground={} coversMonitor={} vrrEnabled={} baselineFrameDelayMs={:.3f} measuredFrameDelayMs={:.3f} frameDelayAddedMs={:.3f} "
        "(the hold on a composed fixed refresh, PushComposedHold.h: a baseline window without it, a trial window with sync interval k and "
        "the Present phase locked kOffsetMs after the vblank, twice; kept only when every trial raises the even share at least 10 points, "
        "capacity waits by at most 3 and drops by at most 2 per window, and the frames' own delay after their deadline (frameDelay: the "
        "mean of each dated frame's first vblank minus its deadline, [cadence] frameDelayMeanMs; Package 20) by at most 0.5 ms, or, when a "
        "window lacks it, the way from the capture callback to the screen (readout + Present-to-screen median; the lock moves time between "
        "the two) by at most 0.5 ms; addedMs = that whole-way difference, frameDelayAddedMs = the per-frame one, -1000000000 unknown; a "
        "window with neither measure decides nothing; any end but a change of the foreground window backs off 1, 2, 4, 8, then 15 minutes; "
        "VEYRA_TEST_RP_LEGACY_COMPOSED_HOLD = 1 turns it off)",
        PushComposedHold::name(composedHold_.state()),PushComposedHold::name(before),composedHold_.reason(),composedHold_.syncInterval(),s.k,
        s.evenPctMin,s.evenPctMax,b.evenMid,t.evenMid,b.waits,t.waits,b.drops,t.drops,b.toScreenP50Ms,t.toScreenP50Ms,b.readoutMs,t.readoutMs,
        b.totalMs(),t.totalMs(),b.totalMs()>=0&&t.totalMs()>=0?t.totalMs()-b.totalMs():-1.0,composedHold_.trials(),composedHold_.kept(),
        composedHold_.backoffs(),composedHold_.state()==PushComposedHold::State::Backoff?(composedHold_.backoffUntilMs()-nowMs)/1000:0.0,
        foreground_,holdCovers_,vrr_.enabled?1:0,b.frameDelayMs,t.frameDelayMs,
        b.hasFrameDelay()&&t.hasFrameDelay()?t.frameDelayMs-b.frameDelayMs:kPushNoFrameDelay));
}
void VideoPresenter::recordOverlay(ID3D12Device* device,ID3D12GraphicsCommandList* list,pipeline::EnhanceGraph& graph,ID3D12Resource* backBuffer,unsigned backBufferIndex,unsigned windowW,unsigned windowH,bool& uploaded,bool& drew){
    uploaded=drew=false;
    auto& board=pushVideoOverlayBoard();
    const auto version=board.version();
    if(!version)return;   // nothing was ever published: one atomic load per present, nothing recorded
    if(!overlay_.create(device,graph.outputFormat(),PushPresentOverlay::modeFor(graph.hdrOutput(),graph.hdr10Output())))return;
    if(version!=overlay_.pictureVersion()){
        uint64_t taken=0;
        const auto image=board.take(taken);
        if(!image){overlay_.clearPicture();overlay_.setPictureVersion(taken);}
        else if(overlay_.upload(list,*image)){overlay_.setPictureVersion(taken);uploaded=true;}
        // Otherwise the new picture waits for a later present (the previous upload or a reader is still in flight) and
        // the picture already uploaded keeps being drawn.
    }
    if(!overlay_.hasPicture())return;
    D3D12_RESOURCE_BARRIER b{};b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;b.Transition.pResource=backBuffer;b.Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore=D3D12_RESOURCE_STATE_PRESENT;b.Transition.StateAfter=D3D12_RESOURCE_STATE_RENDER_TARGET;list->ResourceBarrier(1,&b);
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv{rtvs_->GetCPUDescriptorHandleForHeapStart().ptr+size_t(backBufferIndex)*inc_};
    drew=overlay_.draw(list,rtv,windowW,windowH,sink_.bufferWidth(),sink_.bufferHeight());
    std::swap(b.Transition.StateBefore,b.Transition.StateAfter);list->ResourceBarrier(1,&b);
}
// Stream "s12-pace" (review 1 item 3; review 2 MUST 3: off the presenter thread): why a window that covers its monitor is still
// composed. A worker thread, every 2.5 s while the video window covers its monitor, enumerates the top-level windows from the
// top of the z-order down to ours (EnumWindows, at most 1024) and counts the visible, not cloaked windows of OTHER processes
// that intersect our monitor: how many, how many topmost or layered, whether a taskbar is among them. Numbers only: no titles,
// no program names (a class name is compared with the shell's taskbar classes and never stored). The presenter only reads
// atomics; [present-path] prints the latest result with `truncated` and the walk's duration.
namespace {
struct AboveWalk { HWND root=nullptr; DWORD ours=0; RECT monitor{}; int count=0,topmost=0,layered=0,taskbar=0,visited=0; bool found=false,truncated=false; };
BOOL CALLBACK aboveWalkStep(HWND h,LPARAM param){
    auto& w=*reinterpret_cast<AboveWalk*>(param);
    if(h==w.root){w.found=true;return FALSE;}
    if(++w.visited>1024){w.truncated=true;return FALSE;}
    if(!IsWindowVisible(h))return TRUE;
    DWORD pid=0;GetWindowThreadProcessId(h,&pid);
    if(pid==w.ours)return TRUE;
    BOOL cloaked=FALSE;
    if(SUCCEEDED(DwmGetWindowAttribute(h,DWMWA_CLOAKED,&cloaked,sizeof(cloaked)))&&cloaked)return TRUE;
    RECT r{},overlap{};
    if(!GetWindowRect(h,&r)||!IntersectRect(&overlap,&r,&w.monitor))return TRUE;
    ++w.count;
    const LONG_PTR ex=GetWindowLongPtrW(h,GWL_EXSTYLE);
    if(ex&WS_EX_TOPMOST)++w.topmost;
    if(ex&WS_EX_LAYERED)++w.layered;
    wchar_t cls[32]{};
    if(GetClassNameW(h,cls,32)&&(std::wstring_view(cls)==L"Shell_TrayWnd"||std::wstring_view(cls)==L"Shell_SecondaryTrayWnd"))w.taskbar=1;
    return TRUE;
}
}  // namespace
void VideoPresenter::startAboveWatch(){
    stopAboveWatch();
    if(!window_)return;
    aboveStop_=false;
    const HWND video=window_;
    aboveThread_=std::thread([this,video]{
        while(!aboveStop_.load()){
            if(aboveCovers_.load()){
                AboveWalk w;w.root=GetAncestor(video,GA_ROOT);GetWindowThreadProcessId(w.root,&w.ours);
                MONITORINFO mi{};mi.cbSize=sizeof(mi);
                if(w.root&&GetMonitorInfoW(MonitorFromWindow(video,MONITOR_DEFAULTTONEAREST),&mi)){
                    w.monitor=mi.rcMonitor;
                    const auto start=std::chrono::steady_clock::now();
                    EnumWindows(aboveWalkStep,reinterpret_cast<LPARAM>(&w));
                    aboveMicros_.store(int(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now()-start).count()));
                    aboveCount_.store(w.found||w.truncated?w.count:-1);aboveTopmost_.store(w.topmost);aboveLayered_.store(w.layered);
                    aboveTaskbar_.store(w.taskbar);aboveTruncated_.store(w.truncated?1:0);
                }
            }else{aboveCount_.store(-1);aboveTopmost_.store(-1);aboveLayered_.store(-1);aboveTaskbar_.store(-1);aboveTruncated_.store(0);aboveMicros_.store(-1);}
            std::unique_lock lock(aboveMutex_);
            aboveWake_.wait_for(lock,std::chrono::milliseconds(2500),[this]{return aboveStop_.load();});
        }
    });
}
void VideoPresenter::stopAboveWatch(){
    if(!aboveThread_.joinable())return;
    {std::lock_guard lock(aboveMutex_);aboveStop_=true;}
    aboveWake_.notify_all();
    aboveThread_.join();
}
void VideoPresenter::watchPresentPath(int64_t now100ns,unsigned windowW,unsigned windowH){
    // Stream "present" R2: one [present-path] line whenever what decides the display path changes (checked at most four
    // times a second; the driver's sleep status every 2 s; the hardware composition support once per monitor and chain).
    // Values only: no window titles, no names of other programs, no device names.
    if(!window_||now100ns<presentPathCheck100ns_)return;
    presentPathCheck100ns_=now100ns+2500000;
    // Stream "present" R3: the experiment's counters every 10 s while it is on (prepared, presented as prepared, re-blitted).
    if(blitAheadSwitch_&&now100ns>=blitAheadLog100ns_){
        blitAheadLog100ns_=now100ns+100000000;
        veyra::log::info("present-path",std::format("blitAhead prepared={} presentedAsPrepared={} discarded={} (session totals; VEYRA_EXP_RP_PRESENT_BLIT_AHEAD)",blitAheadPrepared_,blitAheadUsed_,blitAheadDiscarded_));
    }
    if(now100ns>=sleepStatusCheck100ns_){sleepStatusCheck100ns_=now100ns+20000000;sleepStatus_=reflex_.driverStatus();}
    const auto monitor=MonitorFromWindow(window_,MONITOR_DEFAULTTONEAREST);
    if(monitor!=compositionMonitor_){
        compositionMonitor_=monitor;compositionFlags_=-1;
        Microsoft::WRL::ComPtr<IDXGIOutput> output;Microsoft::WRL::ComPtr<IDXGIOutput6> output6;
        UINT flags=0;
        if(sink_.swapChain()&&SUCCEEDED(sink_.swapChain()->GetContainingOutput(&output))&&SUCCEEDED(output.As(&output6))&&SUCCEEDED(output6->CheckHardwareCompositionSupport(&flags)))
            compositionFlags_=int(flags);
    }
    DXGI_SWAP_CHAIN_DESC1 desc{};
    if(sink_.swapChain())sink_.swapChain()->GetDesc1(&desc);
    MONITORINFO mi{};mi.cbSize=sizeof(mi);
    RECT wr{};
    const bool coversMonitor=GetMonitorInfoW(monitor,&mi)&&GetWindowRect(window_,&wr)&&wr.left<=mi.rcMonitor.left&&wr.top<=mi.rcMonitor.top&&wr.right>=mi.rcMonitor.right&&wr.bottom>=mi.rcMonitor.bottom;
    // Stream "s10-display" (review SHOULD 5): the measured window facts for the interface's display-path line.
    pushToScreenBoard().publishWindow(coversMonitor?1:0,compositionFlags_<0?-1:(compositionFlags_&DXGI_HARDWARE_COMPOSITION_SUPPORT_FLAG_WINDOWED)?1:0);
    const HWND root=GetAncestor(window_,GA_ROOT);
    foreground_=root&&GetForegroundWindow()==root?1:0;   // stream "s12-pace": also for [cadence]
    aboveCovers_.store(coversMonitor);   // stream "s12-pace": the worker walks only while ours covers its monitor
    holdCovers_=coversMonitor?1:0;   // Package 19 B1 (review 1 S3): a window not covering its monitor is composed
    const auto region=pushRegionBoard().get();
    // Review S5: Windows' own answer beside the interface's decision (0 none/error, 1 empty, 2 one rectangle, 3 complex).
    int windowRgn=0;
    if(HRGN probe=CreateRectRgn(0,0,0,0)){windowRgn=GetWindowRgn(window_,probe);DeleteObject(probe);}
    const auto& d=sleepStatus_;
    std::string line=std::format("region={} windowRgn={} coversInPicture={} cineBand={} items={} inPictureOverlay={} overlayRollback={} swapEffect={} buffers={} format={} chainFlags=0x{:X} waitable={} maxLatency={} syncInterval={} tearingFlag={} tearingSupported={} "
        "vrrSync={} vrrLevel={} vrrRequested={} vrrActive={} displayInVrrMode={} cadenceVrr={} hwCompositionFlags={} window={}x{} buffer={}x{} coversMonitor={} foreground={} xess={} hdrCopy={} "
        "reflexActive={} reflexEnded={} reflexGuard={} driverStatus={} driverLowLatency={} driverFsVrr={} driverFullscreenIFlip={} driverGameSleep={} driverCplVsync={} "
        "windowsAbove={} windowsAboveTopmost={} windowsAboveLayered={} taskbarAbove={} aboveTruncated={} aboveWalkUs={}",
        pushRegionKindName(region.kind),windowRgn,region.coversInPicture,region.insetBand?1:0,region.items.empty()?std::string("none"):region.items,overlayDrawing_?1:0,overlayLegacy_?1:0,
        unsigned(desc.SwapEffect),desc.BufferCount,unsigned(desc.Format),unsigned(desc.Flags),sink_.waitable()?1:0,sink_.queueLatency(),sink_.presentSyncInterval(),sink_.presentTearing()?1:0,sink_.tearingSupported()?1:0,
        vrrSync_?1:0,gfx::vrrLevel(vrr_),vrr_.requested?1:0,vrr_.enabled?1:0,vrr_.inVrrMode?1:0,cadenceVrr(),compositionFlags_,windowW,windowH,sink_.bufferWidth(),sink_.bufferHeight(),coversMonitor?1:0,
        foreground_,sink_.xess()?1:0,copyBeforePresent_?1:0,
        reflex_.active()?1:0,reflex_.stalled()?1:0,reflexGuardLegacy_?"rollback":"on",d.result,d.known?(d.lowLatency?1:0):-1,d.known?(d.fsVrr?1:0):-1,d.known?(d.fullscreenIFlip?1:0):-1,d.known?(d.useGameSleep?1:0):-1,d.known?(d.cplVsyncOn?1:0):-1,aboveCount_.load(),aboveTopmost_.load(),aboveLayered_.load(),aboveTaskbar_.load(),aboveTruncated_.load(),aboveMicros_.load());
    // Review S6: at most one line per 5 s. A change is logged at once when the last line is 5 s old, otherwise with the
    // latest state when 5 s have passed (changes= counts the states seen meanwhile); an unchanged state is repeated every 10 s.
    if(line!=presentPathLine_){presentPathLine_=line;++presentPathChanges_;}
    const bool changed=presentPathChanges_>0;
    if(!(changed&&now100ns-presentPathLogged100ns_>=50000000)&&now100ns-presentPathLogged100ns_<100000000)return;
    const unsigned changes=presentPathChanges_;presentPathChanges_=0;presentPathLogged100ns_=now100ns;
    // Stream "s10-display": the last second's Present -> vblank figure beside the facts (kept out of `line`, so it does not count as a change).
    const auto toScreen=pushToScreenBoard().read(double(now100ns)/10000);
    veyra::log::info("present-path",line+std::format(" changes={} toScreenP50Ms={:.2f} toScreenP95Ms={:.2f}",changes,toScreen.known?toScreen.p50Ms:-1.0,toScreen.known?toScreen.p95Ms:-1.0)+" (at most one line per 5 s, the latest state; changes = states seen since the last line; the video window's clipping region as the interface set it (full = none, rect = one rectangle), windowRgn = GetWindowRgn (0 none, 2 rectangle, 3 complex), items = the interface items cut out of it; "
        "hwCompositionFlags = IDXGIOutput6::CheckHardwareCompositionSupport, -1 unknown; driver* = NvAPI_D3D_GetSleepStatus, -1 not read (low latency never enabled on this chain); "
        "facts the program can see, not PresentMon's present mode; toScreen* = the last second's Present -> vblank from DXGI frame statistics, -1 unknown; "
        "windowsAbove* = visible windows of other programs above ours in z-order on our monitor while ours covers it (counts only, from a worker thread every 2.5 s; -1 when not covering or not walked yet; aboveTruncated = the walk stopped at 1024 windows))");
}
bool VideoPresenter::readPresentedFrameForTest(gfx::D3D12DeviceContext& ctx,gfx::CommandSlotRing& ring,sink::RgbaImage& image){
    if(presentationQueue_&&!presentationRing_.drainQueue())return false;
    if(!hasPresented_||!sink_.swapChain()||!ring.drainQueue())return false;
    Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
    return SUCCEEDED(sink_.swapChain()->GetBuffer(lastBuffer_,IID_PPV_ARGS(&buffer)))&&sink::readRgba8(ctx,ring,buffer.Get(),image);
}
bool VideoPresenter::ensureCoverageProbe(ID3D12Device* device){
    if(probeStats_)return true;
    std::vector<uint8_t> cs;
    if(!pipeline::loadShaderBytes("HdrCurveCoverage.dxil",cs)||!probePass_.create(device,cs,2,1,1,16)){probeFailed_=true;return false;}
    D3D12_RESOURCE_DESC desc{};desc.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;desc.Width=kProbeStatsBytes;
    desc.Height=1;desc.DepthOrArraySize=desc.MipLevels=1;desc.SampleDesc.Count=1;desc.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_DEFAULT;
    HRESULT hr=device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&probeStats_));
    if(SUCCEEDED(hr)){heap.Type=D3D12_HEAP_TYPE_READBACK;desc.Flags=D3D12_RESOURCE_FLAG_NONE;hr=device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&probeReadback_));}
    if(FAILED(hr)){log::warn("present-probe",std::format("statistics unavailable hr=0x{:X}",unsigned(hr)));probeStats_.Reset();probeReadback_.Reset();probeFailed_=true;return false;}
    D3D12_DESCRIPTOR_HEAP_DESC views{};views.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;views.NumDescriptors=1;
    hr=device->CreateDescriptorHeap(&views,IID_PPV_ARGS(&probeCpuViews_));
    if(FAILED(hr)){log::warn("present-probe",std::format("statistics CPU descriptor failed hr=0x{:X}",unsigned(hr)));probeStats_.Reset();probeReadback_.Reset();probeFailed_=true;return false;}
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};uav.Format=DXGI_FORMAT_R32_UINT;uav.ViewDimension=D3D12_UAV_DIMENSION_BUFFER;uav.Buffer.NumElements=5;
    device->CreateUnorderedAccessView(probeStats_.Get(),nullptr,&uav,{probePass_.heap->GetCPUDescriptorHandleForHeapStart().ptr+probePass_.increment});
    device->CreateUnorderedAccessView(probeStats_.Get(),nullptr,&uav,probeCpuViews_->GetCPUDescriptorHandleForHeapStart());
    log::info("present-probe","GPU statistics 64x36; readback=20 bytes, interval>=250ms, pixelReadbacks=0, additionalSubmits=0");
    return true;
}
void VideoPresenter::publishLiveCoverage(const HdrCurveSettings& curve,pipeline::FrameIdentity identity){
    probePending_=false;
    if(!probeObserved_||!probeReadback_||probeCurve_!=curve||probeIdentity_.epoch!=identity.epoch||probeIdentity_.settingsRevision!=identity.settingsRevision){liveCoverage_={};return;}
    void* mapped=nullptr;const D3D12_RANGE read{0,kProbeStatsBytes};
    const HRESULT hr=probeReadback_->Map(0,&read,&mapped);
    if(FAILED(hr)||!mapped){log::warn("present-probe",std::format("statistics Map failed hr=0x{:X}",unsigned(hr)));liveCoverage_={};return;}
    uint32_t counts[5]{};std::memcpy(counts,mapped,sizeof(counts));const D3D12_RANGE written{};probeReadback_->Unmap(0,&written);
    liveCoverage_={counts[0],counts[1],counts[2],counts[3],counts[0]==kProbeWidth*kProbeHeight};
    // A real black frame has samples with zero events and is valid.
}

void VideoPresenter::close(){
    metadataSent_=false;metadataDirty_=false;lastMetadata_={};sourceMetadata_={};metadataAttempt_={};
    hdrPeakInfo_={};
    refreshMonitor_=nullptr;refreshHz_=0;vrr_={};refreshQueried_=false;vrrSync_=false;displayStateSerial_=0;vrrConfirmAt_.reset();resetCadenceVrr();
    retainedFrame_.reset();
    xessInputId_=0;xessWork_={};xessWorkPosition_=0;
    reflex_.close();reflexFrame_=reflexInputFrame_=0;
    stopAboveWatch();aboveCovers_.store(false);   // stream "s12-pace"
    if(presentationRing_.initialized())presentationRing_.drainQueue();
    thumbs_.reset();frameGroups_.reset();lastReading100ns_=0;   // stream "s12-pace": nothing of the probe is in flight after the drain
    hasPresented_=false;gpuTimer_.close();compositeTarget_.Reset();exclusionUiTarget_.Reset();exclusionHudlessTarget_.Reset();exclusionUiEnabled_=false;copyBeforePresent_=copyEligible_=false;rtvs_.Reset();
    probeStats_.Reset();probeReadback_.Reset();probeCpuViews_.Reset();probePass_={};probePending_=false;probeFailed_=false;probeNext_={};probeCurve_={};probeIdentity_={};liveCoverage_={};pass_={};sink_.shutdown();
    presentMotionPass_={};presentMotion_={};previousXessWidth_=previousXessHeight_=0;
    presentationRing_.shutdown();presentationFence_.Reset();presentationQueue_.Reset();
    if(presentationEvent_){CloseHandle(presentationEvent_);presentationEvent_=nullptr;}
    presentationDevice_=nullptr;presentationFormat_=DXGI_FORMAT_UNKNOWN;window_=nullptr;
    // Stream "present": the in-picture items become cut-outs again at once; the display path is logged anew for the next chain.
    overlay_.reset();overlayDrawing_=false;pushVideoOverlayBoard().stopped();
    presentPathLine_.clear();presentPathCheck100ns_=sleepStatusCheck100ns_=presentPathLogged100ns_=0;presentPathChanges_=0;sleepStatus_={};compositionMonitor_=nullptr;compositionFlags_=-1;
    reflexSleepSeen100ns_=0;   // the overrun guard keeps its state for this presenter's life (one source session)
    prepared_.reset();preparing_=false;
}
void VideoPresenter::startDisplayState(){
    // A new presentation chain (session start): the monitor's stored state
    // applies at once and is checked once more in the background; without one
    // the first configuration waits up to 100 ms for the first answer.
    if(!displayStates_||!window_)return;
    const auto monitor=MonitorFromWindow(window_,MONITOR_DEFAULTTONEAREST);
    refreshMonitor_=monitor;displayGeneration_=displayStates_->generation();
    auto state=displayStates_->state(monitor);
    const bool cached=state.has_value();
    displayStates_->request(window_,"session-start",cached);
    if(!cached)state=displayStates_->wait(monitor,std::chrono::milliseconds(100));
    if(state)applyDisplayState(*state);
    veyra::log::info("display-query",std::format("presentation chain start monitor=0x{:X} cached={} answered={} (read again only on events, never on a timer)",
        reinterpret_cast<uintptr_t>(monitor),cached,state.has_value()));
}
void VideoPresenter::applyDisplayState(const DisplayState& state){
    if(state.monitor!=refreshMonitor_)return;
    const auto hz=state.refreshHz;const auto& vrr=state.vrr;
    if(refreshQueried_&&std::abs(hz-refreshHz_)>0.5)veyra::log::info("display-refresh",std::format("monitor refresh={:.3f} Hz (was {:.3f}; window moved or display mode changed)",hz,refreshHz_));
    refreshHz_=hz;sink_.setDisplayRefreshHz(hz);
    // VEYRA_EXP_PRESENT_VRR_REQUEST: the first state after the vrr-confirm re-read is logged even when it is
    // unchanged, so the kit always finds the second [display-vrr] line (review of 58dfdb96).
    const bool confirmLine=vrrConfirmLog_;vrrConfirmLog_=false;
    if(!(vrr==vrr_)||!refreshQueried_||confirmLine)veyra::log::info("display-vrr",std::format("level={} known={} monitorSupportsVrr={} currentlyCapable={} trueGsync={} capsKnown={} possible={} requested={} active={} displayInVrrMode={} indicator={} simulated={} status={} refreshHz={:.3f} (NVIDIA G-SYNC / G-SYNC Compatible state of the window's monitor; read-only monitor query, per-application setup is a separate explicit action)",gfx::vrrLevel(vrr),vrr.known,vrr.supportsVrr,vrr.currentlyCapable,vrr.trueGsync,vrr.capsKnown,vrr.possible,vrr.requested,vrr.enabled,vrr.inVrrMode,vrr.indicator,vrr.simulated,vrr.status,hz));
    vrr_=vrr;refreshQueried_=true;displayStateSerial_=state.serial;
    // The first new state after a request issued once this chain presented (cadence VRR state). A result of an
    // older query still in flight could be taken for it: rare, and it only affects the cadence figures.
    cadenceConfirm_.applied(cadenceNowMs(),vrr.enabled);
}
double VideoPresenter::displayRefreshHz(){
    if(!window_)return 0;
    if(!displayStates_)return refreshHz_;
    const auto monitor=MonitorFromWindow(window_,MONITOR_DEFAULTTONEAREST);
    const char* reason="presenter";
    if(monitor!=refreshMonitor_){
        // Never apply the previous monitor's VRR/cap to a moved window; its own
        // stored state (an earlier visit) applies at once when there is one.
        refreshMonitor_=monitor;refreshHz_=0;vrr_={};refreshQueried_=false;displayStateSerial_=0;reason="monitor-change";cadenceConfirm_.monitorChanged();
    }
    if(const auto generation=displayStates_->generation();generation!=displayGeneration_){displayGeneration_=generation;reason="display-change";}
    // request() starts a query only when this monitor's state is stale or
    // missing, so calling it every loop costs a lock and a lookup.
    if(vrrConfirmAt_&&std::chrono::steady_clock::now()>=*vrrConfirmAt_){vrrConfirmAt_.reset();vrrConfirmLog_=vrrRequestSwitch_;cadenceConfirm_.otherReadIssued();displayStates_->request(window_,"vrr-confirm",true);}
    else if(statsVrrReread_){statsVrrReread_=false;cadenceConfirm_.otherReadIssued();displayStates_->request(window_,"slipstream-stats",true);}
    else if(cadenceConfirm_.due(cadenceNowMs()))displayStates_->request(window_,"cadence-confirm",true);
    else displayStates_->request(window_,reason);
    if(const auto state=displayStates_->state(monitor);state&&state->serial!=displayStateSerial_)applyDisplayState(*state);
    return refreshHz_;
}
PresentationSettings VideoPresenter::configurePresentation(gfx::D3D12DeviceContext& ctx,PresentationSettings requested,bool fg,std::wstring& status){
    // The NVIDIA choice only runs on an NVIDIA adapter, where it implies the
    // low queue. Another adapter keeps the plain switch's value; the UI retains
    // the choice for the next NVIDIA session (syncNvidiaLowLatencyQueue).
    const bool nvidia=ctx.adapter().isNvidia;
    // VEYRA_EXP_PRESENT_LOW_QUEUE_OFF=1 (off unless set; read once per process): present as the original
    // build did in BENCH1 ([pacing] requested=false/0/1): no low queue (no media-deadline hold before a
    // present) and no NVIDIA low latency, whatever the saved preference says. VSync, the one-deep display
    // queue and VRR are unchanged. docs/PRESENTATION_LATENCY.md section 6, arm "lowqueue-off".
    static const bool lowQueueOff=[]{wchar_t v[4]{};return GetEnvironmentVariableW(L"VEYRA_EXP_PRESENT_LOW_QUEUE_OFF",v,4)==1&&v[0]==L'1';}();
    if(lowQueueOff){
        if(requested.enabled||requested.nvidiaLowLatency!=NvidiaLowLatency::Off)
            veyra::log::info("slipstream-present",std::format("lowQueueOff applied requestedLowQueue={} requestedNvidia={}",requested.enabled?1:0,int(requested.nvidiaLowLatency)));
        requested.enabled=false;requested.nvidiaLowLatency=NvidiaLowLatency::Off;
    }
    if(!nvidia)requested.nvidiaLowLatency=NvidiaLowLatency::Off;
    else if(requested.nvidiaLowLatency!=NvidiaLowLatency::Off)requested.enabled=true;
    bool wanted=requested.hdrFgCompatibility&&copyEligible_;
    wchar_t copyOverride[4]{};
    if(GetEnvironmentVariableW(L"VEYRA_TEST_HDR_PRESENT_COPY",copyOverride,4)&&copyOverride[1]==L'\0'){
        if(copyOverride[0]==L'0')wanted=false;
        // Only bounded regression tests may force the copy path on SDR.
        else if(copyOverride[0]==L'1'&&!sink_.xess())wanted=true;
    }
    if(wanted!=copyBeforePresent_){
        // Switching is infrequent and runs on the presentation owner thread.
        // Drain once before changing the target, never in the per-frame path.
        if(presentationRing_.initialized()&&!presentationRing_.drainQueue()){
            veyra::log::warn("present-copy","compatibility switch deferred: presentation queue drain failed");
        }else{
            copyBeforePresent_=wanted;
            if(wanted&&!refresh(ctx.device())){
                copyBeforePresent_=false;
                veyra::log::warn("present-copy","compatibility target setup failed; retaining direct presentation");
            }
            if(!copyBeforePresent_)compositeTarget_.Reset();
            veyra::log::info("present-copy",std::format("requested={} eligible={} enabled={} (user preference; switch drains once)",requested.hdrFgCompatibility,copyEligible_,copyBeforePresent_));
        }
    }
    const bool reflexDisabled=reflex_.disable();reflexFrame_=reflexInputFrame_=0;
    const bool followDisplay=requested.outputRate==OutputRateMode::FollowDisplay;
    if(followDisplay){
        const double hz=displayRefreshHz();
        if(hz>=1.0&&std::isfinite(hz)){requested.outputRate=OutputRateMode::Custom;requested.customFps=hz;}
        else requested.outputRate=OutputRateMode::Off;
    }
    auto effective=requested;
    effective.hdrFgCompatibility=copyBeforePresent_;
    std::wstring capNotice;
    if((xessActive())&&requested.outputRate!=OutputRateMode::Off){
        // Provider owns generated Present calls. Capping our real-frame input
        // would change the source cadence, not cap its final output.
        effective.outputRate=OutputRateMode::Off;
        capNotice=L"此补帧提供方暂不支持独立输出限帧，已保留设置";
    }
    // 可变刷新: when the applied monitor mode can request VRR, Automatic presents like
    // explicit Vsync - the G-SYNC/FreeSync + V-SYNC combination. Inside the
    // VRR range the panel starts a refresh when the frame arrives, so the
    // VSync wait is about zero and nothing tears; above the range the
    // one-deep VSync queue below holds. Without VRR (switch off, another
    // monitor, driver setting off) Automatic stays Present(0,0).
    displayRefreshHz();
    const bool wasVrrSync=vrrSync_;
    vrrSync_=vrrSyncWanted(requested,vrr_);
    // VRR presentation just started: ask the driver once more whether it runs.
    if(vrrSync_&&!wasVrrSync)vrrConfirmAt_=std::chrono::steady_clock::now()+std::chrono::seconds(3);
    if(vrrSync_){requested.display=DisplaySync::Vsync;effective.display=DisplaySync::Vsync;}
    bool vsync=presentationVsync(requested),tearing=presentationTearing(requested);
    // VEYRA_EXP_PRESENT_TEARING (off unless "1"): present like the Tearing choice (sync interval 0
    // + DXGI_PRESENT_ALLOW_TEARING, no display-queue wait) where VSync would apply, only while the
    // driver reports the display in VRR mode, no frame generation runs, no provider presents and
    // no output cap below the display rate (Follow display is allowed) is set. Anything else: VSync as before.
    {
        PushTearingInputs in;
        in.switchOn=tearingSwitch_;in.vsync=vsync;in.tearingSupported=sink_.tearingSupported();in.frameGeneration=fg;
        in.outputCap=effective.outputRate==OutputRateMode::Custom&&!followDisplay;in.provider=xessActive();in.vrrLevel=gfx::vrrLevel(vrr_);
        const char* refusal=pushTearingRefusal(in);
        tearingExperiment_=refusal==nullptr;
        if(tearingExperiment_){vsync=false;tearing=true;}
        const char* reason=refusal?refusal:"active";
        if(tearingSwitch_&&reason!=tearingReason_){
            tearingReason_=reason;
            veyra::log::info("slipstream-present",std::format("experiment=tearing active={} reason={} vrrLevel={}",tearingExperiment_?1:0,reason,in.vrrLevel));
        }
    }
    providerOwnedPresentation_=xessActive();
    // The interface translates this line piece by piece at " · " and "；"
    // (UiLanguage), so every piece is its own catalog entry without separators.
    const auto join=[](std::initializer_list<std::wstring> pieces){
        std::wstring line;
        for(const auto& piece:pieces)if(!piece.empty())line+=(line.empty()?L"":L" · ")+piece;
        return line;
    };
    const std::wstring syncMode=vrrSync_?L"显示同步：自动 + 可变刷新":requested.display==DisplaySync::Automatic?L"显示同步：自动":vsync?L"显示同步：垂直同步":L"显示同步：允许撕裂";
    const std::wstring syncDetail=vrrSync_?(gfx::vrrLevel(vrr_)>=4?L"屏幕跟着画面刷新，不撕裂":L"已请求，等待驱动确认"):requested.display==DisplaySync::Automatic?L"不撕裂，也不等待垂直同步（延迟最低）":L"";
    if(!reflexDisabled){effective.enabled=false;effective.nvidiaLowLatency=NvidiaLowLatency::Off;sink_.configurePacing(false,vsync,tearing);status=join({L"英伟达低延迟撤销失败，请关闭视频后重试",syncMode,syncDetail});return effective;}
    if(xessActive()){
        // The provider owns Present for its generated frames, so neither the
        // latency waiter nor an output cap can reach them. Only the DXGI VSync
        // bit still applies (XeSS accepts it on the proxy chain).
        effective.enabled=false;
        effective.nvidiaLowLatency=NvidiaLowLatency::Off;
        providerOwnedPresentation_=true;
        sink_.configurePacing(false,vsync,tearing);
        status=join({L"XeSS 提供方自行调度：英伟达低延迟与输出上限不生效，选择已保留",syncMode,syncDetail});
        return effective;
    }
    providerOwnedPresentation_=false;
    // Only explicit VSync can queue presents behind the display, so only VSync
    // keeps a one-deep display queue, and the engine really waits for it: it
    // acquires the latency object before reading the next capture frame
    // (without frame generation) and before every present, so no frame sits
    // in DXGI's queue. Before latency-min B3 VSync set latency 1 without
    // anyone waiting, which does not limit the queue (7 frames in the DXGI
    // probe; DLSS 6X on 320 Hz 12.2/18.4 ms present->scanout, field: "twice
    // 1.4.4's latency" on a 60 Hz panel, 2026-10-01). Automatic replaces an
    // unshown frame and Tearing never waits: acquiring the latency object
    // there would throttle presents to the refresh, the wait they avoid.
    const bool paced=vsync&&sink_.configurePacing(true,vsync,tearing);
    const bool restored=paced||sink_.configurePacing(false,vsync,tearing);
    const std::wstring queue=paced?(vrrSync_?L"可变刷新：超过屏幕最高刷新时只排 1 帧":L"垂直同步：屏幕队列 1 帧，读帧前等待刷新"):vsync?L"垂直同步：屏幕队列控制不可用":restored?L"":L"显示队列恢复失败";
    std::wstring cap;
    if(followDisplay)cap=std::format(L"输出上限：跟随显示器 {:.0f} Hz",requested.customFps);
    else if(requested.outputRate==OutputRateMode::Custom)cap=std::format(L"输出上限：{:.3f} FPS",requested.customFps);
    else cap=L"输出上限：关闭";
    if(!requested.enabled){status=join({nvidia?L"英伟达低延迟：关":L"",queue,syncMode,syncDetail,effective.outputRate==OutputRateMode::Custom?cap:L"",capNotice});return effective;}
    // Source cadence owns Sleep. Generated/copy work on the presentation queue
    // carries out-of-band markers, never another source-frame Sleep.
    std::wstring latency=L"低延迟队列：已开启";
    if(requested.nvidiaLowLatency!=NvidiaLowLatency::Off){
        // Stream "present" R11: a reconfiguration starts the guard's warm-up again; once the guard ended low latency it stays
        // off for this source session (review S7), with its own status text.
        reflexGuard_.restartWarmup(double(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count())/1e6);
        if(reflexGuard_.ended()){effective.nvidiaLowLatency=NvidiaLowLatency::Off;latency=L"英伟达低延迟：等待多次晚于采集画面到达，本次播放已关闭";}
        else if(reflex_.enable(ctx.device(),fg,presentationQueue_.Get()))
            latency=L"英伟达低延迟：开（已启用）";
        else{effective.nvidiaLowLatency=NvidiaLowLatency::Off;latency=L"英伟达低延迟不可用，当前使用低排队（详见日志）";}
    }
    status=join({latency,cap,queue,syncMode,syncDetail});
    return effective;
}
namespace {
struct OwnOverlap { RECT host{}; HWND root=nullptr; DWORD pid=0; unsigned count=0; };
BOOL CALLBACK countOwnOverlap(HWND candidate,LPARAM parameter){
    auto& o=*reinterpret_cast<OwnOverlap*>(parameter);
    if(candidate==o.root||!IsWindowVisible(candidate))return TRUE;
    DWORD pid=0;GetWindowThreadProcessId(candidate,&pid);
    if(pid!=o.pid)return TRUE; // only this program's own windows; never another process's
    RECT r{},both{};
    if(GetWindowRect(candidate,&r)&&IntersectRect(&both,&r,&o.host))++o.count;
    return TRUE;
}
// What an unprivileged program can see of its video window on the desktop (VEYRA_EXP_RP_STATS=1 only):
// rectangles, the clipping region the QML layer cuts for covers (main.cpp syncVideoCovers), its own
// windows over the picture, the top-level window's styles. No titles, nothing of other processes.
PushWindowFacts readWindowFacts(HWND host){
    PushWindowFacts f;
    if(!host||!IsWindow(host))return f;
    RECT hostRect{};
    if(!GetWindowRect(host,&hostRect))return f;
    f.known=true;
    f.hostLeft=hostRect.left;f.hostTop=hostRect.top;f.hostRight=hostRect.right;f.hostBottom=hostRect.bottom;
    MONITORINFO monitor{};monitor.cbSize=sizeof(monitor);
    if(GetMonitorInfoW(MonitorFromWindow(host,MONITOR_DEFAULTTONEAREST),&monitor)){
        f.monLeft=monitor.rcMonitor.left;f.monTop=monitor.rcMonitor.top;f.monRight=monitor.rcMonitor.right;f.monBottom=monitor.rcMonitor.bottom;
    }
    if(HRGN region=CreateRectRgn(0,0,0,0)){
        f.regionKind=pushRegionKind(GetWindowRgn(host,region));
        if(f.regionKind>0){
            const DWORD bytes=GetRegionData(region,0,nullptr);
            f.regionRects=bytes>=sizeof(RGNDATAHEADER)?long((bytes-sizeof(RGNDATAHEADER))/sizeof(RECT)):-1;
        }
        DeleteObject(region);
    }
    const HWND root=GetAncestor(host,GA_ROOT);
    const LONG_PTR style=root?GetWindowLongPtrW(root,GWL_STYLE):0,exStyle=root?GetWindowLongPtrW(root,GWL_EXSTYLE):0;
    const LONG_PTR hostEx=GetWindowLongPtrW(host,GWL_EXSTYLE);
    f.rootPopup=(style&WS_POPUP)!=0;f.rootCaption=(style&WS_CAPTION)==WS_CAPTION;f.rootMaximized=root&&IsZoomed(root);
    f.rootTopmost=(exStyle&WS_EX_TOPMOST)!=0;f.rootLayered=(exStyle&WS_EX_LAYERED)!=0;f.hostLayered=(hostEx&WS_EX_LAYERED)!=0;
    f.hostVisible=IsWindowVisible(host)!=FALSE;f.rootForeground=root&&GetForegroundWindow()==root;
    OwnOverlap overlap;overlap.host=hostRect;overlap.root=root;overlap.pid=GetCurrentProcessId();
    EnumWindows(countOwnOverlap,reinterpret_cast<LPARAM>(&overlap));
    f.ownOverlaps=overlap.count;
    return f;
}
bool slipstreamSwitch(const wchar_t* name){
    wchar_t value[4]{};
    const DWORD length=GetEnvironmentVariableW(name,value,4);
    return length==1&&value[0]==L'1';
}
}
void VideoPresenter::openSlipstreamExperiments(){
    latency_.reset();cadence_.reset();
    liveCadence_=std::make_unique<PushCadenceWindow>();nextLiveCadence100ns_=0;pushLiveCadenceBoard().clear();
    if(sink_.slipstreamStats()){latency_=std::make_unique<PushPresentLatency>();cadence_=std::make_unique<PushCadenceWindow>();}
    tearingSwitch_=slipstreamSwitch(L"VEYRA_EXP_PRESENT_TEARING");
    vrrRequestSwitch_=slipstreamSwitch(L"VEYRA_EXP_PRESENT_VRR_REQUEST");
    windowFactsSwitch_=slipstreamSwitch(L"VEYRA_EXP_PRESENT_WINDOW_FACTS");
    tearingExperiment_=false;tearingReason_=nullptr;
    if(tearingSwitch_||vrrRequestSwitch_)
        veyra::log::info("slipstream-present",std::format("switches tearing={} vrrRequest={} stats={}",tearingSwitch_?1:0,vrrRequestSwitch_?1:0,latency_?1:0));
    // VEYRA_EXP_PRESENT_VRR_REQUEST, once per process: read the NVIDIA G-SYNC profile for this
    // program (read-only, the same inspection the G-SYNC check button starts) on a worker and log
    // what its repair would change. Nothing is written: a write stays the user's explicit action.
    static bool profileInspected=false;
    if(vrrRequestSwitch_&&!profileInspected){
        profileInspected=true;
        wchar_t path[MAX_PATH]{};
        const DWORD length=GetModuleFileNameW(nullptr,path,MAX_PATH);
        if(length==0||length>=MAX_PATH){veyra::log::info("slipstream-present","vrrProfile state=unavailable reason=module-path");return;}
        // Joined when the process's statics are destroyed: this holder is constructed after the logger
        // (which has logged long before), so it is destroyed first and the worker never logs into a
        // destroyed logger (review of 58dfdb96).
        struct ProfileWorker{std::thread thread;~ProfileWorker(){if(thread.joinable())thread.join();}};
        static ProfileWorker profileWorker;
        try{
            profileWorker.thread=std::thread([executable=std::wstring(path,length)]{
                const auto result=gfx::inspectVrrProfile(executable);
                const auto plan=gfx::planVrrProfileRepair(result.snapshot);
                // Values only: never the path or the profile name (they can carry the user name).
                veyra::log::info("slipstream-present",std::format("vrrProfile error={} driverStatus={} exists={} isolated={} appMode={}/{} appRequest={}/{} globalMode={} globalRequest={} configured={} repairAllowed={} repairWouldChange={} (read-only; the G-SYNC button in Professional > Display writes it)",
                    int(result.error),result.driverStatus,result.snapshot.exists?1:0,result.snapshot.isolated?1:0,
                    result.snapshot.settings[0].value,result.snapshot.settings[0].local?1:0,result.snapshot.settings[1].value,result.snapshot.settings[1].local?1:0,
                    result.snapshot.global[0].value,result.snapshot.global[1].value,result.snapshot.configured()?1:0,plan.allowed?1:0,plan.changes()?1:0));
            });
        }catch(const std::exception&){veyra::log::info("slipstream-present","vrrProfile state=unavailable reason=thread");}
    }
}
void VideoPresenter::latencyObserved(int64_t arrival100ns,int64_t decoded100ns,int64_t pickup100ns){
    if(!latency_)return;
    latency_->setRefreshMs(refreshHz_>=1.0?1000.0/refreshHz_:0.0);
    for(const auto& dated:sink_.datedScanouts())latency_->scanout(dated.id,dated.scanout100ns);
    latency_->presented(sink_.lastPresentId(),{arrival100ns,decoded100ns,pickup100ns,lastPresentCallHost100ns_,lastPresentReturnHost100ns_});
    const int64_t now=lastPresentReturnHost100ns_;
    if(windowFactsSwitch_)watchWindow(now);
    if(!latency_->due(now))return;
    PushPresentContract contract;
    contract.syncInterval=sink_.presentSyncInterval();contract.tearing=sink_.presentTearing();
    contract.queueLatency=sink_.queueLatency();contract.waitable=sink_.waitable();contract.compositionMode=sink_.compositionMode();
    veyra::log::info("slipstream-latency",formatSlipstreamLatency(latency_->take(now),contract));
    veyra::log::info("slipstream-scanout",formatSlipstreamScanout(sink_.takeScanoutAudit(),contract.syncInterval));
    if(cadence_){
        // Every Present call of the window (real and generated) against the panel's refresh and the driver's
        // VRR state as last read (PushCadence.h; the fixed-refresh figures are a model of sync interval 1).
        const auto grid=sink_.refreshGrid();
        const double hz=refreshHz_>=1.0?refreshHz_:grid.period100ns>0?1e7/grid.period100ns:0.0;
        veyra::log::info("slipstream-cadence",formatSlipstreamCadence(cadence_->takeAtLastPresent(hz,cadenceVrr(),
            grid.period100ns>0?double(grid.lastVblank100ns)/10000:-1.0)));
    }
    // Every 5 s: the driver's VRR state as last read (a cached value: no query). Only with
    // VEYRA_EXP_PRESENT_WINDOW_FACTS=1 also the window facts (desktop queries on this thread) and a forced
    // re-read of the VRR state on the display worker for the next window (nothing waits for it).
    veyra::log::info("slipstream-present",std::format("vrr level={} known={} requested={} active={} displayInVrrMode={} refreshHz={:.3f} reread={} (driver state as last read)",
        gfx::vrrLevel(vrr_),vrr_.known?1:0,vrr_.requested?1:0,vrr_.enabled?1:0,vrr_.inVrrMode?1:0,refreshHz_,windowFactsSwitch_?1:0));
    if(!windowFactsSwitch_)return;
    windowFacts_=readWindowFacts(window_);windowCheckAt_=now+2500000;
    veyra::log::info("slipstream-present",formatSlipstreamWindow("periodic",windowFacts_));
    statsVrrReread_=true;
}
void VideoPresenter::watchWindow(int64_t now100ns){
    // VEYRA_EXP_RP_STATS=1 only: four times a second, one line when a dialog, menu, tip or badge opens or
    // closes over the picture (the video window's region or this program's windows over it change), or
    // the window moves, resizes or loses the foreground.
    if(!latency_||now100ns<windowCheckAt_)return;
    windowCheckAt_=now100ns+2500000;
    const auto facts=readWindowFacts(window_);
    if(pushWindowChanged(facts,windowFacts_))veyra::log::info("slipstream-present",formatSlipstreamWindow("change",facts));
    windowFacts_=facts;
}
Microsoft::WRL::ComPtr<ID3D12Resource> VideoPresenter::presentedResourceForTest() {
    Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
    if(presentationQueue_&&!presentationRing_.drainQueue())return buffer;
    if(hasPresented_&&sink_.swapChain())sink_.swapChain()->GetBuffer(lastBuffer_,IID_PPV_ARGS(&buffer));
    return buffer;
}

// Optional HDR10 metadata hint. Windows/monitors may ignore it; the curve itself
// is applied to pixels independently. Cache only accepted swapchain state.
void VideoPresenter::applyHdrMetadata(pipeline::EnhanceGraph& graph,const HdrMetadataSettings& m,const HdrCurveSettings& resolvedCurve,pipeline::FrameIdentity identity) {
    const auto& src=graph.sourceColor();
    sourceMetadata_.observe(identity.epoch,src.isHdrPath(),src.hdrMasteringPeakNits,src.hdrMaxCllNits,src.hdrMaxFallNits);
    // An SDR clip carries no HDR metadata, so resolving it would report the generic
    // HDR10 fallback (1000 nit) as if it were measured. Treat that as "no hint" and
    // clear instead - unless the user forced values, which stays their explicit call.
    const bool forced=m.masteringPeakNits||m.maxCllNits||m.maxFallNits;
    const bool hint=m.enabled&&graph.hdr10Output()&&(src.isHdrPath()||forced);
    if(!hint&&!metadataSent_)return;
    auto* chain=sink_.swapChain4();
    if(!chain)return;
    const auto now=std::chrono::steady_clock::now();
    if(!hint){
        if(metadataSent_&&now-metadataAttempt_>=std::chrono::seconds(2)){
            metadataAttempt_=now;
            const HRESULT hr=chain->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_NONE,0,nullptr);
            log::info("hdr-metadata",std::format("clear swapchain metadata hr=0x{:08X}",unsigned(hr)));
            if(SUCCEEDED(hr)){metadataSent_=false;metadataDirty_=false;metadataAttempt_={};}
        }
        return;
    }
    DXGI_HDR_METADATA_HDR10 md{};
    // BT.2020 primaries and D65 in DXGI's 1/50000 units.
    md.RedPrimary[0]=35400;md.RedPrimary[1]=14600;
    md.GreenPrimary[0]=8500;md.GreenPrimary[1]=39850;
    md.BluePrimary[0]=6550;md.BluePrimary[1]=2300;
    md.WhitePoint[0]=15635;md.WhitePoint[1]=16450;
    // ① Output-aware: describe what the curve actually produces, not the source.
    auto light=resolveHdrMetadataLuminance(m,sourceMetadata_);
    if(resolvedCurve.enabled&&resolvedCurve.peakCapNits){light.cll=std::min(light.cll,resolvedCurve.peakCapNits);light.fall=std::min(light.fall,light.cll);}
    md.MaxMasteringLuminance=light.peak;md.MinMasteringLuminance=light.minX10000;
    md.MaxContentLightLevel=uint16_t(light.cll);md.MaxFrameAverageLightLevel=uint16_t(light.fall);
    if(metadataSent_&&!metadataDirty_&&std::memcmp(&lastMetadata_,&md,sizeof(md))==0)return;
    if(now-metadataAttempt_<std::chrono::seconds(2))return;
    const HRESULT hr=chain->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10,sizeof(md),&md);
    log::info("hdr-metadata",std::format("SetHDRMetaData hr=0x{:08X} masteringPeak={} minX10000={} maxCLL={} maxFALL={} epoch={} (swapchain hint; monitor delivery unverified)",
        unsigned(hr),md.MaxMasteringLuminance,md.MinMasteringLuminance,md.MaxContentLightLevel,md.MaxFrameAverageLightLevel,identity.epoch));
    if(SUCCEEDED(hr)){
        lastMetadata_=md;metadataSent_=true;metadataDirty_=false;metadataAttempt_={};
    }else{
        metadataAttempt_=now;
    }
}

}
