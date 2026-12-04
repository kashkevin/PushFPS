#pragma once
#include "veyra/diagnostics/GpuTimer.h"
#include "veyra/gfx/PresentSink.h"
#include <dxgi1_6.h> // DXGI_HDR_METADATA_HDR10 (custom: HDR static metadata)
#include "veyra/pipeline/GpuPassUtils.h"
#include "veyra/engine/PreviewView.h"
#include "veyra/engine/HdrOutputTuning.h"
#include "veyra/gfx/CommandSlotRing.h"
#include "veyra/gfx/ReflexSession.h"
#include "veyra/gfx/NvidiaVrr.h"
#include "veyra/engine/PresentationSettings.h"
#include "veyra/engine/PresentCapture.h"
#include "veyra/engine/DisplayStateService.h"
#include "veyra/engine/PushPresentTiming.h"
#include "veyra/engine/PushCadence.h"
#include "veyra/engine/PushPresentOverlay.h"
#include "veyra/engine/PushFgHealth.h"
#include "veyra/engine/PushOnScreenCadence.h"
#include "veyra/engine/PushPhaseLock.h"
#include "veyra/engine/PushComposedHold.h"
#include "veyra/engine/PushRideThrough.h"
#include "veyra/engine/PushFrameProbe.h"
#include "veyra/engine/PushDownscale.h"
#include <string>
#include <memory>
#include <chrono>
#include <array>
#include <optional>
#include <utility>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
namespace veyra::gfx { class D3D12DeviceContext; class CommandSlotRing; }
namespace veyra::pipeline { class EnhanceGraph; }
namespace veyra::sink { struct RgbaImage; }
namespace veyra::engine {
class PushFrameThumb;
class VideoPresenter {
public:
    // Live recording hook; the object must outlive every present() call.
    void setCapture(PresentCapture* capture){capture_=capture;}
    // Shared refresh/VRR states (the engine's); must outlive the presenter.
    void setDisplayStates(DisplayStateService* states){displayStates_=states;}
    // Stream "s12-pace": defined in VideoPresenter.cpp, where PushFrameThumb is complete (thumbs_ is a unique_ptr to it; an
    // inline constructor or destructor would instantiate its deleter in every file that only sees the forward declaration).
    VideoPresenter();
    ~VideoPresenter();
    VideoPresenter(const VideoPresenter&)=delete;
    VideoPresenter& operator=(const VideoPresenter&)=delete;
    // mediaClockPaced: the owner already waits on a media clock before each
    // source (file playback). Retained for diagnostics; XeLL low latency must
    // stay enabled or the provider refuses generation (result -15).
    bool open(gfx::D3D12DeviceContext&, HWND, pipeline::EnhanceGraph&, bool captureCompatible=false, bool mediaClockPaced=false);
    bool present(gfx::D3D12DeviceContext&,gfx::CommandSlotRing&,pipeline::EnhanceGraph&,unsigned slot,bool generated,bool referencesValid=true,int comparison=0,bool baseReference=false,float split=.5f,pipeline::FrameIdentity identity={},PreviewView view={},int64_t sourcePts100ns=-1,bool retainUnchanged=false);
    // Stream "present" R3 (VEYRA_EXP_RP_PRESENT_BLIT_AHEAD=1, off by default): a frame that is GPU-ready before its deadline
    // has its blit recorded and submitted now; present() with the same arguments at the deadline then only calls Present.
    // False when it does not apply (switch off, XeSS, shared queue) or failed: present() then works as always.
    bool prepare(gfx::D3D12DeviceContext&,gfx::CommandSlotRing&,pipeline::EnhanceGraph&,unsigned slot,bool generated,bool referencesValid=true,int comparison=0,bool baseReference=false,float split=.5f,pipeline::FrameIdentity identity={},PreviewView view={},int64_t sourcePts100ns=-1);
    bool blitAheadEnabled()const{return blitAheadSwitch_&&presentationQueue_!=nullptr&&!sink_.xess();}
    // Counters for the experiment's log: prepared, presented as prepared, discarded (another frame or a changed window).
    uint64_t blitAheadPrepared()const{return blitAheadPrepared_;}
    uint64_t blitAheadUsed()const{return blitAheadUsed_;}
    uint64_t blitAheadDiscarded()const{return blitAheadDiscarded_;}
    void close();
    // Owner-thread graph replacement boundary. Native DXGI remains attached to
    // its HWND; provider-owned presentation must be shut down before its graph.
    bool prepareGraphChange();
    // Explicit lifecycle regression: simulate an overlay retaining the chain.
    Microsoft::WRL::ComPtr<IDXGISwapChain3> swapChainForTest()const{return sink_.swapChain();}
    // Present-sink providers (XeSS) block inside Present while pacing
    // their generated frames. A helper-thread Present was tried on
    // 2026-09-22 (X3): the provider then estimated its period from the
    // longer hand-off intervals and the source rate fell 51 -> 24/s at 44%
    // GPU. The synchronous call stays; see FG_INDEPENDENT_REPAIR_EXECUTION.
    // stallUs > 0: a live source; a driver low-latency Sleep longer than this,
    // repeatedly, ends NVIDIA Low Latency for the session (ReflexSession).
    bool beginSourceInput(uint64_t stallUs=0);
    // Stream "present" R11: the capture sample read after this source's low-latency Sleep arrived at arrival100ns (host
    // steady clock, 100 ns). Measures how far the Sleep ran past it ([fg-health]) and, on a capture card with frame
    // generation, ends low latency once it keeps doing so (PushReflexOverrunGuard). Owner thread; O(1).
    void sourceArrived(int64_t arrival100ns,bool physicalCapture,bool frameGeneration,uint64_t mailboxReplaced=0);
    // R11: the overrun guard ended NVIDIA low latency for this source session (EngineController's status line).
    bool reflexOverrunEnded()const{return reflexGuard_.ended();}
    bool beginSourceProcessing();
    void sourceProcessed(pipeline::FrameIdentity);
    PresentationSettings configurePresentation(gfx::D3D12DeviceContext&,PresentationSettings,bool fg,std::wstring& status);
    bool presentationReady(){return sink_.presentationReady();}
    gfx::PresentSink::RefreshGrid refreshGrid()const{return sink_.refreshGrid();}
    // Stream "s12-pace" ([cadence], engine/PushOnScreenCadence.h): a generated frame waited this long (ms) for display-queue
    // capacity before its Present (owner thread).
    void capacityWaited(double ms){onScreen_.capacityWait(ms);}
    // Stream "s12-pace" (review 2 MUST 1): the time (host 100 ns) at which one more frame-statistics reading is wanted (about one
    // refresh after the last reading), 0 when none. The owner's wait may end there, take it with sampleStatistics(), and wait on.
    int64_t statisticsReadingDue()const;
    void sampleStatistics(int64_t now100ns);
    // ... and why a paced Present began late (PushOnScreenCadence::presentLateness).
    void presentLateness(double lateMs,unsigned subframe,double readyLateMs,double capacityMs){onScreen_.presentLateness(lateMs,subframe,readyLateMs,capacityMs);}
    // Stream "s12-pace" experiment VEYRA_EXP_RP_PHASE_LOCK=1 (engine/PushPhaseLock.h, OFF by default): the time a paced, ready
    // frame is presented at: its deadline, or an earlier slot `offset` after a vblank of the display's own clock. Never later
    // than the deadline. outputInterval100ns: the content interval / multiplier. Owner thread.
    int64_t phaseLockDue(int64_t deadline100ns,int64_t now100ns,double outputInterval100ns);
    // True with the experiment switch, and (Package 19 B1, engine/PushComposedHold.h) while the hold on a composed fixed
    // refresh is in its trial or kept: then the lock runs at PushComposedHold::kOffsetMs after the vblank.
    bool phaseLockSwitch()const{return phaseLockSwitch_||composedHold_.lock();}
    // The frame just presented went out advanceMs before its own deadline (review 1 MUST 2: moves are counted here, at the Present).
    void phaseLockPresented(double advanceMs){if(phaseLockSwitch())onScreen_.phaseLockPresented(advanceMs);}
    // Package 19 B2: this paced Present measured against the other deadline-margin cap ([cadence] lateOver1msAtOtherCap):
    // shiftMs = how much later its deadlines would be there (negative: earlier).
    void lateAtOldCap(double lateMs,double readyLateMs,double shiftMs){onScreen_.lateAtOldCap(lateMs,readyLateMs,shiftMs);}
    void setOtherMarginCapMs(double ms){otherMarginCapMs_=ms;}
    // Package 19 B1: a generated frame was dropped because it waited too long for display capacity (the hold's trial counts it).
    void capacityDropped(){++holdCapacityDrops_;}
    // Package 20 (stream "s15-time", round 3, PushRideThrough.h): how long a ready real frame may wait for display capacity while
    // the pair behind it is ready: from the monitor's known refresh and the sync interval in use (no display query).
    double rideThroughLimitMs()const{return PushRideThrough::limitMs(refreshHz_,unsigned(std::max(1,sink_.presentSyncInterval())));}
    // Package 19 B1: the engine's delay readout of the last second (callback -> real frame's Present returned), for the
    // composed hold's whole-way test (PushComposedHold::kTotalSlackMs).
    void noteDelayReadout(double ms){if(ms>0&&ms<1000){holdReadoutSum_+=ms;++holdReadoutSeconds_;}}
    bool waitPresentationReady(unsigned ms){return sink_.waitPresentationReady(ms);}
    uint64_t beginReflex(){const auto id=reflexInputFrame_;reflexInputFrame_=0;reflex_.renderStart(id);return id;}
    void endReflex(uint64_t id){reflex_.renderEnd(id);}
    void cancelReflexInput(){if(reflexInputFrame_)reflex_.mark(reflexInputFrame_,1);reflexInputFrame_=0;}
    void reflexFrame(uint64_t id){reflexFrame_=id;}
    // Stream "s12-pace" (review 2 SHOULD 4): the next presented frame's subframe (0 real) and its group's frame count.
    // Package 19 B1: outputInterval100ns, the content interval / multiplier of that group (the Present spacing wanted).
    void frameInfo(unsigned subframe,unsigned groupFrames,double outputInterval100ns=0){probeSubframe_=subframe;probeGroupFrames_=groupFrames;if(outputInterval100ns>0)holdOutputInterval100ns_=outputInterval100ns;}
    // Package 20 (stream "s15-time"): the time the schedule meant the next Present for (host 100 ns; 0 = not a paced frame).
    // [cadence] frameDelay* dates the vblank that showed it against this (PushOnScreenCadence::vblankMinusDeadlineMs).
    void frameDeadline(int64_t deadline100ns){frameDeadline100ns_=deadline100ns;}
    // Package 20 (stream "s15-time", engine/PushLateSpread.h): the panel's refresh follows the Presents (variable refresh: the
    // measured refresh period well above the panel's own) or its clock stands still: a Present moved by a millisecond is shown
    // a millisecond later. False on a fixed refresh (composed or not), with tearing, XeSS or no refresh rate known.
    bool refreshFollowsFrames()const;
    // True while XeSS owns Present: the low-latency queue and the output
    // cap cannot reach provider-generated frames, so the UI greys them out.
    bool providerOwnedPresentation()const{return providerOwnedPresentation_;}
    // Native presentation has its own command ring and a GPU-side producer
    // fence wait. XeSS shares the graph ring and must not re-enter it.
    bool independentQueue()const{return presentationQueue_!=nullptr;}

    bool reflexActive()const{return reflex_.active();}
    bool reflexDisablePending()const{return reflex_.disablePending();}
    bool reflexFailed()const{return reflex_.failed();}
    bool reflexStalled()const{return reflex_.stalled();}
    // Host time (steady clock, 100 ns) of the last swap-chain Present call, taken
    // just before it as RTSS and PresentMon do: the 1% low counts these, not
    // returns, whose spacing also carries the call's own 0.2-0.6 ms jitter.
    int64_t lastPresentCallHost100ns()const{return lastPresentCallHost100ns_;}
    // Slipstream (VEYRA_EXP_RP_STATS=1): called after a REAL frame's present with the host 100 ns
    // stamps the frame carries (network arrival, decoded, engine pickup); joins the scanout dated by
    // DXGI frame statistics and writes one [slipstream-latency] line per 5 s. No-op without the switch.
    void latencyObserved(int64_t arrival100ns,int64_t decoded100ns,int64_t pickup100ns);
    // VEYRA_EXP_PRESENT_TEARING: whether the last configurePresentation replaced VSync by
    // sync interval 0 + DXGI_PRESENT_ALLOW_TEARING (docs/PRESENTATION_LATENCY.md).
    bool tearingExperimentActive()const{return tearingExperiment_;}
    bool pacingActive()const{return sink_.pacingActive();}
    uint64_t generation()const{return generation_;}
    // Explicit integration-test capture only; never called by playback/export.
    bool readPresentedFrameForTest(gfx::D3D12DeviceContext&,gfx::CommandSlotRing&,sink::RgbaImage&);
    // A visible HDR panel can request sparse GPU statistics. No pixel readback.
    void observeHdrCoverage(bool on){probeObserved_=on;if(!on)liveCoverage_={};}
    const HdrCurveCoverage& liveCurveCoverage() const { return liveCoverage_; }
    // Test-only buffer reference for lossless HDR readback. Drains the private
    // queue; caller drains the shared queue and releases before resize/close.
    Microsoft::WRL::ComPtr<ID3D12Resource> presentedResourceForTest();
    uint64_t submittedCount() const {return sink_.presentCount();}
    // PushFPS stream "delay90" ([slipstream-sizes]): the swap chain's back buffer extent.
    uint32_t backBufferWidth() const {return sink_.bufferWidth();}
    uint32_t backBufferHeight() const {return sink_.bufferHeight();}
    uint64_t consumerFenceValue(uint64_t sharedValue)const{return presentationQueue_?presentationRing_.lastSignaledValue():sharedValue;}
    double cpuWaitMilliseconds(const gfx::CommandSlotRing& shared)const{return presentationQueue_?presentationRing_.cpuWaitMilliseconds():shared.cpuWaitMilliseconds();}
    uint64_t xessGeneratedCount() const {return sink_.xess()?sink_.xess()->generatedCount():0;}
    uint64_t xessPresentedCount() const {return sink_.xess()?sink_.xess()->presentedCount():0;}
    bool xessActive() const {return sink_.xess()!=nullptr;}
    bool xessFailed() const {return xessFailed_;}
    // Sustained under-rate may suppress SDK-owned XeSS-FG generation over a
    // stable interval (xefgSwapChainSetEnabled); re-enabling goes through the
    // per-frame history reset, never a per-frame toggle.
    void setXessGenerationSuppressed(bool v){xessGenerationSuppressed_=v;}
    bool xessGenerationSuppressed() const {return xessGenerationSuppressed_;}
    // Monitor refresh for the live output budget and 跟随显示器, from the shared
    // DisplayStateService. It is read again only on events: a new presentation
    // chain, the window moving to another monitor, a display change or
    // 重新检测, and one VRR confirmation (vrrConfirmAt_); never on a timer.
    // This accessor never waits on QueryDisplayConfig or NVIDIA's driver calls.
    double displayRefreshHz();
    // Variable refresh state of that monitor (NVIDIA only), read with it.
    gfx::VrrState displayVrr()const{return vrr_;}
    // VRR state for the cadence figures and VEYRA_EXP_PRESENT_EVEN_CADENCE: 1 enabled, 0 fixed refresh (read after
    // the first present), -1 unknown (PushCadence.h pushVrrCadenceState).
    int cadenceVrr()const{
        return pushVrrCadenceState(vrr_.known,vrr_.enabled,cadenceConfirm_.readAfterPresent(),vrrConfirmAt_.has_value(),cadenceConfirm_.recentResize(cadenceNowMs()));
    }
    // The 可变刷新 rule: the switch is on, Automatic is selected and VRR is
    // possible on the monitor, so Automatic presents like explicit Vsync.
    // vrrSync() is what the last configurePresentation applied.
    static bool vrrSyncWanted(const PresentationSettings& requested,const gfx::VrrState& vrr){
        return requested.variableRefresh&&requested.display==DisplaySync::Automatic&&gfx::vrrLevel(vrr)>=3;
    }
    bool vrrSync()const{return vrrSync_;}
    // Stream "s12-settings": the driver's low-latency mode as last read (NvAPI_D3D_GetSleepStatus every 2 s): 1 on, 0 off, -1 not read.
    int driverLowLatencyState()const{return sleepStatus_.known?(sleepStatus_.lowLatency?1:0):-1;}
    // Review 3 SHOULD 8: the swap chain's maximum frame latency in force ([present-path] maxLatency): 1, 3, or -1 unknown.
    int queueLatencyNow()const{return sink_.queueLatency();}
    diagnostics::GpuSample blitTiming(ID3D12Fence* f,uint64_t revision=0,uint64_t epoch=0){gpuTimer_.collect(presentationFence_?presentationFence_.Get():f);if((revision&&gpuTimer_.last().identity.settingsRevision!=revision)||(epoch&&gpuTimer_.last().identity.epoch!=epoch)){diagnostics::GpuSample pending;pending.state=diagnostics::SampleState::Pending;return pending;}return gpuTimer_.last().gpu[size_t(diagnostics::GpuStage::Blit)];}
    // Application-side frame-generation timing for present-sink backends
    // (XeSS): the copies, barriers and provider prepare work recorded on
    // our list. collect() is idempotent, so this is safe alongside blitTiming.
    diagnostics::GpuSample fgTiming(ID3D12Fence* f,uint64_t revision=0,uint64_t epoch=0){gpuTimer_.collect(f);if((revision&&gpuTimer_.last().identity.settingsRevision!=revision)||(epoch&&gpuTimer_.last().identity.epoch!=epoch)){diagnostics::GpuSample pending;pending.state=diagnostics::SampleState::Pending;return pending;}return gpuTimer_.last().gpu[size_t(diagnostics::GpuStage::FgBatch)];}
std::vector<diagnostics::GpuFrameTiming> takeGpuTimings(ID3D12Fence* fence){gpuTimer_.collect(presentationFence_?presentationFence_.Get():fence);return gpuTimer_.takeCompleted();}
void recordGpuTimings(){gpuTimer_.recordCompleted();}
private:
    // Custom: HDR10 static metadata for the display (MaxCLL / MaxFALL / mastering
    // peak). Sent only when it changes, and cleared when the HDR10 path stops.
    void applyHdrMetadata(pipeline::EnhanceGraph& graph,const HdrMetadataSettings& metadata,const HdrCurveSettings& resolvedCurve,pipeline::FrameIdentity identity);
    bool metadataSent_=false,metadataDirty_=false;
    // The source's mastering/CLL values are absent on many frames; holding the last
    // real value keeps the reported metadata steady instead of flapping to the
    // fallback (which re-sent it on nearly every frame).
    HdrSourceMetadata sourceMetadata_{};
    gfx::PresentSink::DisplayPeakInfo hdrPeakInfo_{};
    std::chrono::steady_clock::time_point metadataAttempt_{};
    DXGI_HDR_METADATA_HDR10 lastMetadata_{};
    gfx::ReflexSession reflex_;
    uint64_t reflexFrame_=0,reflexInputFrame_=0,generation_=0;
    int64_t lastPresentCallHost100ns_=0;
    int64_t lastPresentReturnHost100ns_=0;
    // Slipstream experiments, read once per swap-chain creation (open() without reuse).
    std::unique_ptr<PushPresentLatency> latency_;
    std::unique_ptr<PushCadenceWindow> cadence_; // [slipstream-cadence], with latency_ (VEYRA_EXP_RP_STATS=1)
    // Live readout (always): a 1 s window published to pushLiveCadenceBoard() for the interface's counters.
    std::unique_ptr<PushCadenceWindow> liveCadence_;int64_t nextLiveCadence100ns_=0;
    // Cadence VRR state (pushVrrCadenceState): readings issued after this chain's first present
    // (cadence-confirm, vrr-confirm, slipstream-stats); a resize / full-screen change makes it unknown for 3 s.
    PushVrrConfirmSchedule cadenceConfirm_;
    void resetCadenceVrr(){cadenceConfirm_.reset();}
    static double cadenceNowMs(){return double(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count())/1e6;}
    bool tearingSwitch_=false,vrrRequestSwitch_=false,tearingExperiment_=false;
    // vrrConfirmLog_: the next display state is logged even when unchanged (vrr-confirm with the VRR switch).
    // statsVrrReread_: STATS asks the display worker for a forced VRR re-read on the next presenter loop.
    bool vrrConfirmLog_=false,statsVrrReread_=false;
    // VEYRA_EXP_PRESENT_WINDOW_FACTS=1 (with STATS): the window facts and the forced VRR re-read run only then,
    // because they query the desktop from the presenting thread (review: keep them out of ordinary STATS runs).
    bool windowFactsSwitch_=false;
    PushWindowFacts windowFacts_{};
    int64_t windowCheckAt_=0;
    void watchWindow(int64_t now100ns);
    const char* tearingReason_=nullptr;
    void openSlipstreamExperiments();
    // Stream "present" R1: the in-picture interface items (PushVideoOverlay.h); off with VEYRA_TEST_RP_LEGACY_VIDEO_OVERLAY.
    PushPresentOverlay overlay_;
    bool overlayLegacy_=false;
    // Records the overlay into `list` after the picture; returns whether a copy was recorded / a draw was recorded.
    void recordOverlay(ID3D12Device*,ID3D12GraphicsCommandList*,pipeline::EnhanceGraph&,ID3D12Resource* backBuffer,unsigned backBufferIndex,unsigned windowW,unsigned windowH,bool& uploaded,bool& drew);
    // Stream "present" R2: [present-path], on change (checked at most 4 times a second, the driver's sleep status every 2 s).
    std::string presentPathLine_;
    int64_t presentPathCheck100ns_=0,sleepStatusCheck100ns_=0,presentPathLogged100ns_=0;unsigned presentPathChanges_=0;
    gfx::ReflexSession::DriverStatus sleepStatus_{};
    // Stream "s12-pace": the measured on-screen hold of each frame ([cadence] every 10 s) and the opt-in phase lock.
    PushOnScreenCadence onScreen_;
    int64_t frameDeadline100ns_=0;   // Package 20: the next Present's deadline (frameDeadline), used once
    PushOnScreenCadence::Summary lastOnScreen_{};
    bool phaseLockSwitch_=false;double phaseLockOffsetMs_=kPushPhaseLockDefaultOffsetMs;const char* phaseLockRefusalLogged_=nullptr;int64_t phaseLockCounted_=0;int foreground_=-1;
    void observeOnScreen(bool generated);
    // Package 19 (stream "s14-present", B1; engine/PushComposedHold.h): the hold on a composed fixed refresh. Owner thread.
    PushComposedHold composedHold_;
    bool composedHoldSwitch_=false;   // not rolled back (VEYRA_TEST_RP_LEGACY_COMPOSED_HOLD); read once
    double otherMarginCapMs_=1.5;     // Package 19 B2: the cap [cadence] lateOver1msAtOtherCap compares with
    int holdCovers_=-1;               // PushFPS's window covers its monitor (1), not (0), unknown (-1): the 250 ms watch
    double holdOutputInterval100ns_=0;
    uint64_t holdCapacityDrops_=0;    // generated frames dropped for display capacity, this [cadence] window
    double holdToScreenSum_=0;unsigned holdToScreenSeconds_=0;   // per-second Present -> vblank medians of this window
    double holdReadoutSum_=0;unsigned holdReadoutSeconds_=0;     // per-second delay readouts of this window
    void applyComposedHold();         // before every Present: the sync interval it asks for
    void judgeComposedHold(const PushOnScreenCadence::Summary& s,const PushCadenceContext& c,double nowMs);   // every [cadence] window
    // Stream "s12-pace" (review 2 MUST 3): the windows-above walk on its own thread; the presenter reads only these atomics.
    void startAboveWatch();
    void stopAboveWatch();
    std::thread aboveThread_;std::mutex aboveMutex_;std::condition_variable aboveWake_;
    std::atomic<bool> aboveStop_{false},aboveCovers_{false};
    std::atomic<int> aboveCount_{-1},aboveTopmost_{-1},aboveLayered_{-1},aboveTaskbar_{-1},aboveTruncated_{0},aboveMicros_{-1};
    // Stream "s12-pace" frame probe (PushFrameThumb.h / PushFrameProbe.h, [frame-probe] every 10 s): a thumbnail of every
    // presented frame, recorded at the end of its blit list (independent presentation queue only), read back when done;
    // restored to Package 16 (no probe) by VEYRA_TEST_RP_LEGACY_FRAME_PROBE / PACKAGE16.
    std::unique_ptr<PushFrameThumb> thumbs_;
    PushFrameProbe frameProbe_;
    PushFrameGroups frameGroups_{frameProbe_};
    uint64_t thumbSequence_=0;
    bool thumbSwitch_=true;
    // Stream "s12-pace": "Steadier fine detail" (PushDownscale.h): allowed unless PushLegacyPart::PresentDownscale17 restores
    // Package 16; used only while the user's choice (pushSteadyDetail) is on; the kernel; the last state logged ([present-path] shrink).
    bool downscaleArea_=true;
    PushShrinkKernel shrinkKernelChoice_=PushShrinkKernel::AreaSharp;
    struct ShrinkLogged { int kernel=-1,transfer=-1,fx100=-1,fy100=-1; } shrinkLogged_;
    void noteShrink(PushShrinkKernel kernel,PushTransfer transfer,PushShrinkFootprint footprint);
    bool statsReadings_=true;int64_t lastReading100ns_=0;   // stream "s12-pace": extra readings (PushLegacyPart::StatsReadings17)
    unsigned probeSubframe_=0,probeGroupFrames_=0;
    HMONITOR compositionMonitor_=nullptr;int compositionFlags_=-1;
    bool overlayDrawing_=false;
    void watchPresentPath(int64_t now100ns,unsigned windowW,unsigned windowH);
    // Stream "present" R11.
    PushReflexOverrunGuard reflexGuard_;
    bool reflexGuardLegacy_=false;
    int64_t reflexSleepSeen100ns_=0;uint64_t lastMailboxReplaced_=0;
    bool providerOwnedPresentation_=false;
    PresentCapture* capture_=nullptr;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> presentationQueue_;
    Microsoft::WRL::ComPtr<ID3D12Fence> presentationFence_;
    HANDLE presentationEvent_=nullptr;
    gfx::CommandSlotRing presentationRing_;
    diagnostics::GpuTimer gpuTimer_;
    gfx::PresentSink sink_;
    pipeline::GraphicsPass pass_;
    pipeline::ComputePass presentMotionPass_;
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>,2> presentMotion_;
    PreviewView previousXessView_{};
    unsigned previousXessWidth_=0,previousXessHeight_=0;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> rtvs_;
    // One bounded GPU-only composition surface, shared by sequential lists on
    // the presentation queue. Recreated only after that queue has drained.
    Microsoft::WRL::ComPtr<ID3D12Resource> compositeTarget_;
    Microsoft::WRL::ComPtr<ID3D12Resource> exclusionUiTarget_,exclusionHudlessTarget_;
    bool exclusionUiEnabled_=false;
    bool copyBeforePresent_=false,copyEligible_=false;
    unsigned inc_=0;
    static constexpr unsigned kProbeWidth=64,kProbeHeight=36,kProbeStatsBytes=5*sizeof(uint32_t);
    pipeline::ComputePass probePass_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> probeCpuViews_;
    Microsoft::WRL::ComPtr<ID3D12Resource> probeStats_,probeReadback_;
    uint64_t probeFenceValue_=0;
    bool probePending_=false,probeObserved_=false,probeFailed_=false;
    HdrCurveSettings probeCurve_{};
    pipeline::FrameIdentity probeIdentity_{};
    std::chrono::steady_clock::time_point probeNext_{};
    HdrCurveCoverage liveCoverage_{};
    bool ensureCoverageProbe(ID3D12Device*);
    void publishLiveCoverage(const HdrCurveSettings&,pipeline::FrameIdentity);
    unsigned lastBuffer_=0;bool hasPresented_=false;
    struct RetainedFrame {
        ID3D12Fence* producer=nullptr;
        uint64_t fence=0;
        unsigned slot=0,width=0,height=0;
        bool generated=false,referencesValid=false,baseReference=false,visible=false;
        int comparison=0;float split=.5f;
        PreviewView view{};
        pipeline::FrameIdentity identity{};
        HMONITOR monitor=nullptr;
        HdrCurveSettings displayCurve{};
        uint64_t overlay=0;   // stream "present": the in-picture readouts' version drawn into it
        bool operator==(const RetainedFrame&)const=default;
    };
    std::optional<RetainedFrame> retainedFrame_;
    // Stream "present" R3: what present() needs after the blit's submission, and the frame a prepared blit belongs to.
    struct PendingPresent {
        uint64_t reflexFrame=0;bool generated=false;
        std::chrono::steady_clock::time_point presentStart{},resizeEnd{},beginEnd{};
        double slotWaitStart=0;pipeline::FrameIdentity identity{};bool resized=false;
        unsigned windowW=0,windowH=0;RetainedFrame retained{};bool ahead=false;
        uint64_t overlayVersion=0;   // the in-picture readouts' version this frame carries (0: none)
    };
    struct PreparedKey {
        unsigned slot=0;bool generated=false,referencesValid=false,baseReference=false;int comparison=0;float split=.5f;
        pipeline::FrameIdentity identity{};PreviewView view{};int64_t sourcePts100ns=-1;
        bool operator==(const PreparedKey&)const=default;
    };
    bool dxgiPresent(PendingPresent&,gfx::CommandSlotRing&);
    std::optional<std::pair<PreparedKey,PendingPresent>> prepared_;
    bool preparing_=false,blitAheadSwitch_=false;
    uint64_t blitAheadPrepared_=0,blitAheadUsed_=0,blitAheadDiscarded_=0;int64_t blitAheadLog100ns_=0;
    HWND window_=nullptr;
    ID3D12Device* presentationDevice_=nullptr;
    DXGI_FORMAT presentationFormat_=DXGI_FORMAT_UNKNOWN;
    bool captureCompatible_=false;
    std::chrono::steady_clock::time_point lastResize_{};
    unsigned viewWidth_=0,viewHeight_=0;
    HMONITOR bufferMonitor_=nullptr;
    unsigned monitorWidth_=0,monitorHeight_=0;
    std::chrono::steady_clock::time_point nextCostLog_{};
    std::chrono::steady_clock::time_point lastXessFrame_{};
    pipeline::FrameIdentity lastXessIdentity_{};
    int64_t lastXessPts100ns_=-1;
    bool xessWasEnabled_=false;
    bool xessFailed_=false;
    bool xessGenerationSuppressed_=false;
    HMONITOR refreshMonitor_=nullptr;double refreshHz_=0;gfx::VrrState vrr_{};bool refreshQueried_=false,vrrSync_=false;
    DisplayStateService* displayStates_=nullptr;
    uint64_t displayStateSerial_=0,displayGeneration_=0;
    // VRR presentation may start or stop after it is requested or when the
    // window enters/leaves fullscreen: one forced query 3 s after that settles.
    std::optional<std::chrono::steady_clock::time_point> vrrConfirmAt_;
    void startDisplayState();
    void applyDisplayState(const DisplayState&);
    uint32_t xessInputId_=0;
    struct XessWork {pipeline::FrameIdentity identity{};uint32_t id=0;};
    std::array<XessWork,4> xessWork_{};
    size_t xessWorkPosition_=0;
    bool refresh(ID3D12Device*);
};
}
