#include "veyra/sink/CaptureAudioSession.h"
#include "veyra/sink/WasapiAudioSink.h"
#include "veyra/sink/ArrivalClockMapping.h"
#include "veyra/sink/CaptureAudioDsp.h"
#include "veyra/sink/CaptureSyncTarget.h"
#include "veyra/sink/AudioLatencyController.h"
#include "veyra/sink/AudioOwnClock.h"
#include "veyra/sink/AudioPopGuard.h"
#include "veyra/remoteplay/SmartLinkShared.h"
#include "veyra/diagnostics/CapturePcmRecording.h"
#include "veyra/engine/PushGapEvidence.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <format>
extern "C" {
#include <libswresample/swresample.h>
}
namespace veyra::sink {
namespace {
int64_t hostTime(){return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()/100;}
}
struct CaptureAudioSession::Impl : AudioPcmSource {
    diagnostics::CapturePcmRecording recording;
    struct Chunk {std::vector<uint8_t> bytes;double pts=0;bool discontinuity=false;};
    WAVEFORMATEX format{};
    std::wstring excludedEndpoint;
    AudioFormat layout;unsigned validBits=0;bool floating=false;
    AudioFormat pcmFormat()const override{return layout;}
    mutable std::mutex mutex;
    std::condition_variable wake;
    std::deque<Chunk> input;
    size_t inputBytes=0,convertingBytes=0;
    // PCM queue: contiguous storage with a head cursor instead of a deque.
    // pull() used to copy and pop_front one sample at a time under the mutex
    // (8ch/48k: ~3840 deque operations per 10 ms) while the capture thread
    // waited on the same lock (sweep 2026-09-22 C5).
    struct PcmQueue {
        std::vector<float> data;size_t head=0;
        size_t size()const{return data.size()-head;}
        bool empty()const{return size()==0;}
        void clear(){data.clear();head=0;}
        const float* begin()const{return data.data()+head;}
        float operator[](size_t i)const{return data[head+i];}
        void append(const float* first,const float* last){compact();data.insert(data.end(),first,last);}
        void popFront(size_t n){head=std::min(data.size(),head+n);if(head==data.size())clear();}
        void compact(){if(head>=65536&&head*2>=data.size()){data.erase(data.begin(),data.begin()+ptrdiff_t(head));head=0;}}
    } pcm;
    double headPts=0;
    AudioFrameTimeline pcmTimeline;
    uint64_t pcmHead=0,pcmTail=0;
    std::optional<double> pullEnd;
    bool haveHead=false,pendingReset=false;
    std::atomic<bool> stop{false};
    std::atomic<float> gain{1};
    std::atomic<unsigned> mode{0};std::atomic<int> offset{0};
    // Remote Play experiments: written by setRemotePlayExperiments() only while no thread runs, read
    // by the audio owner after start() (thread creation orders the two).
    bool fastRecover=false,lowBuffer=false;
    // Round 3 (AudioPopGuard.h), same rules: statsOn = VEYRA_EXP_RP_STATS, smooth, adaptive. Arrival gaps
    // are written by push() under the mutex and read by the audio owner under it.
    bool statsOn=false,smooth=false,adaptive=false;
    // Phase 2: VEYRA_EXP_RP_SMARTLINK set (observe or apply): report the buffer to SmartLink and, only while its
    // decision is fresh and in apply mode, let its audioTargetMs raise the playout reserve (AudioPopGuard.h).
    bool smartlink=false;
    // VEYRA_EXP_RP_AUDIO_OWN_CLOCK (AudioOwnClock.h), same rules. The newest shown frame that came with its
    // arrival time is kept apart from the newest shown frame, so generated frames cannot hide it.
    bool ownClock=false;double ownVideoHost=0,ownVideoArrival=0;uint64_t ownVideoObservation=0;
    AudioMsHistogram arrivalGaps;double pendingGapMaxMs=0;std::atomic<uint64_t> concealed{0};
    // Adaptive (phase 2): relative arrival delay of each push for the forgetting quantile; when the owner falls
    // behind, the last slot keeps the largest of the rest.
    std::array<double,32> pendingDelays{};size_t pendingDelayCount=0;
    double videoPts=0,videoHost=0;bool haveVideo=false;
    std::optional<int64_t> videoArrival;
    uint64_t videoObservation=0;
    double ingressMapping=0;bool haveIngress=false;
    ArrivalClockMapping ingressClock;
    int64_t lastArrival=0;
    CaptureAudioState state;
    std::thread thread;
    static constexpr double maxAutoDelayMs=1500,maxQueuedMs=2000;
    double queuedMs()const{return 1000.0*(pcm.size()/layout.channels)/kAudioRate+1000.0*(inputBytes+convertingBytes)/format.nAvgBytesPerSec;}
    void queueChanged(){state.bufferedMs=queuedMs();state.bufferHighWaterMs=std::max(state.bufferHighWaterMs,state.bufferedMs);}
    void clearPcmLocked(){pcm.clear();haveHead=false;pcmTimeline.clear();pcmHead=pcmTail=0;pullEnd.reset();}
    void clearPcm(){std::lock_guard lock(mutex);clearPcmLocked();queueChanged();}
    void discardPcm(size_t frames){
        pcm.popFront(frames*layout.channels);pcmHead+=frames;
        headPts=pcmTimeline.at(double(pcmHead)).value_or(headPts);
        pcmTimeline.discardBefore(pcmHead);queueChanged();
    }
    // VEYRA_EXP_RP_AUDIO_FAST_RECOVER: remove up to `frames` from the head of the PCM queue with a
    // crossfade (AudioLatencyController.h), clamped to what the queue holds beyond the fade. quietRms > 0:
    // only if that window is quiet; the scan covers just the cut and its fade (callers ask for at most
    // maxQuietDropMs there, about 600 frames). Returns frames removed. Mutex held, audio owner.
    size_t dropHeadLocked(size_t frames,size_t fade,double quietRms){
        const size_t available=pcm.size()/layout.channels;
        if(available<=fade)return 0;
        frames=std::min(frames,available-fade);
        if(!frames)return 0;
        float* head=pcm.data.data()+pcm.head;
        if(quietRms>0&&audioWindowRms(head,frames+fade,layout.channels)>=quietRms)return 0;
        if(!audioCrossfadeSplice(head,available,layout.channels,frames,fade))return 0;
        discardPcm(frames);return frames;
    }
    void fail(const wchar_t* reason){std::lock_guard lock(mutex);state.available=false;state.running=false;state.outputRecovering=false;state.skewMs.reset();state.error=reason;}
    size_t pull(float* dst,size_t frames,double* pts)override{
        std::lock_guard lock(mutex);
        const size_t take=std::min(frames,pcm.size()/layout.channels);
        *pts=haveHead?headPts:-1;
        if(take)std::memcpy(dst,pcm.begin(),take*layout.channels*sizeof(float));
        recording.pulled(dst,take*layout.channels);
        discardPcm(take);pullEnd=take?std::optional<double>(headPts):std::nullopt;
        return take;
    }
    std::optional<double> lastPullEndPtsMs()const override{return pullEnd;}
    bool padUnderruns()const override{return false;}
    void observeRenderedPcm(const float* samples,size_t frames,unsigned channels,unsigned padding)override{recording.rendered(samples,frames,channels,padding);}
    void run(){
        AudioRenderer renderer;
        renderer.requestLowLatencyPeriod(lowBuffer);
        renderer.requestSmoothEdges(smooth);
        bool endpointReady=false;int64_t retryAt=0;
        // VEYRA_EXP_RP_AUDIO_FAST_RECOVER (audio owner only): video delay median, arrival drift,
        // playout controller; counters for the [remoteplay-audio] line.
        AudioVideoDelayFilter videoDelay;AudioArrivalDrift arrivalDrift;AudioLatencyController controller;
        uint64_t controllerUnderruns=0,deviceChanges=0;int64_t lastRecovery=0,nextExperimentLog=0;
        double lastErrorMs=0;AudioRatioArming ratioArming;
        // Low buffer gives up for the rest of this stream after a failed open of a low-latency stream
        // or kLowBufferUnderrunLimit endpoint underruns while PCM was arriving (scheduling, not network).
        static constexpr uint64_t kLowBufferUnderrunLimit=8;uint64_t lowBufferUnderruns=0;
        auto abandonLowBuffer=[&](const char* why){
            renderer.requestLowLatencyPeriod(false);
            log::warn("remoteplay-audio",std::format("low-latency endpoint period abandoned for this stream: {}; reopening with the original buffer",why));
        };
        const bool experimentLog=fastRecover||lowBuffer||statsOn||smooth||adaptive||ownClock;
        AudioOwnClockTarget ownTarget;uint64_t lastOwnObservation=0;
        if(ownClock)log::info("remoteplay-audio","ownClock=1 (automatic sync: the schedule's picture term is the local picture delay, not the video timestamp)");
        if(experimentLog)log::info("remoteplay-audio",std::format("experiments fastRecover={} lowBuffer={} smooth={} adaptive={} stats={}",fastRecover?1:0,lowBuffer?1:0,smooth?1:0,adaptive?1:0,statsOn?1:0));
        // Round 3 (audio owner only): statistics window, pop totals, adaptive playout reserve.
        AudioStatsWindow statsWindow;uint64_t popsTotal=0,tailsSeen=0;AudioAdaptivePlayout playout;
        playout.reset(double(hostTime())/10000,20.0);
        auto noteHardReset=[&]{if(statsOn&&renderer.started())statsWindow.hardReset();};
        int64_t nextSmartLink=0;double smartlinkAskMs=0;
        const bool injectEndpointLoss=GetEnvironmentVariableW(L"VEYRA_TEST_CAPTURE_AUDIO_ENDPOINT_LOSS",nullptr,0)>0;
        const bool injectSlowStart=GetEnvironmentVariableW(L"VEYRA_TEST_CAPTURE_AUDIO_SLOW_START",nullptr,0)>0;
        bool startupDelayed=false;
        bool injected=false;uint64_t endpointPumps=0;
        SwrContext* swr=nullptr;
        const auto inputFormat=floating?AV_SAMPLE_FMT_FLT:format.wBitsPerSample==16?AV_SAMPLE_FMT_S16:AV_SAMPLE_FMT_S32;
        auto makeResampler=[&](SwrContext*& result)->bool{
            AVChannelLayout out{},in{};
            const int outResult=av_channel_layout_from_mask(&out,layout.mask);
            const int inResult=av_channel_layout_from_mask(&in,layout.mask);
            const int configured=outResult<0||inResult<0?-1:swr_alloc_set_opts2(&result,&out,AV_SAMPLE_FMT_FLT,kAudioRate,&in,inputFormat,format.nSamplesPerSec,0,nullptr);
            av_channel_layout_uninit(&in);av_channel_layout_uninit(&out);
            if(configured<0||!result||swr_init(result)<0){swr_free(&result);return false;}
            return true;
        };
        if(!makeResampler(swr)){log::error("capture-audio","resampler initialization failed");renderer.shutdown();fail(L"音频重采样初始化失败");return;}
        log::info("capture-audio-resampler",std::format("inputRate={} outputRate={} filter=default-kaiser continuousHistory=1 blockAgc=0 floatHeadroom=1",format.nSamplesPerSec,kAudioRate));
        const auto releaseSwr=[](SwrContext* value){swr_free(&value);};
        std::unique_ptr<SwrContext,decltype(releaseSwr)> resampler(swr,releaseSwr);
        double filteredError=0,correctionPpm=0;
        double correctionQueuedMs=0;bool correctionReserveLimited=false;
        CaptureRateCorrection rateCorrection;
        int64_t nextCorrection=0;
        int64_t lastReset=0;
        int64_t allowanceAnchor=-1;ReserveChangeAllowance allowance; // review fix B1: a reserve change is not trouble
        int64_t nextSyncLog=0;
        int64_t nextPeakLog=0;
        // Sample findings since the last report (see the report below).
        uint64_t heldPadding=0,heldNonFinite=0,heldOverRange=0;double heldPeak=0;bool sampleReported=false;
        unsigned appliedMode=mode.load();int appliedOffset=offset.load();
        CaptureSyncTarget syncTarget;
        CaptureSyncTarget::Result syncEstimate;
        uint64_t lastVideoObservation=0;
        uint64_t lastUnderruns=0;
        uint64_t lastUnderrunFrames=0,lastSilenceFrames=0;
        uint64_t lastEmptyPulls=0;
        int64_t starvationSince=0;
        static constexpr int64_t liveUnderrunGrace100ns=300000; // 30 ms
        bool endpointEventReady=false;
        auto clearCorrection=[&]{
            filteredError=correctionPpm=0;nextCorrection=hostTime()+2500000;
            ratioArming.reset();if(fastRecover)controller.reset(double(hostTime())/10000);
            const int result=rateCorrection.set(swr,0);
            if(result<0){log::error("capture-audio",std::format("clear compensation failed code={}",result));return false;}
            std::lock_guard lock(mutex);state.driftCorrectionPpm=0;return true;
        };
        auto recoverEndpoint=[&]{
            const auto error=renderer.lastError();renderer.shutdown();endpointReady=false;retryAt=hostTime()+5000000;
            // Fast recovery: the first reopen after a device change 50 ms later instead of 500 ms;
            // repeated failures within 5 s keep the original spacing.
            if(fastRecover&&hostTime()-lastRecovery>50000000)retryAt=hostTime()+500000;
            lastRecovery=hostTime();++deviceChanges;
            if(injectEndpointLoss&&GetEnvironmentVariableW(L"VEYRA_TEST_CAPTURE_AUDIO_LONG_OUTAGE",nullptr,0)>0)
                retryAt=hostTime()+40000000;
            clearPcm();swr_close(swr);if(swr_init(swr)<0){fail(L"音频重采样重置失败");return false;}
            if(!clearCorrection())return false;
            endpointEventReady=false;
            std::lock_guard lock(mutex);input.clear();inputBytes=convertingBytes=0;pendingReset=false;haveVideo=false;
            state.available=false;state.running=false;state.skewMs.reset();state.endpointBufferedMs=0;
            state.outputRecovering=true;
            state.error=error==HRESULT_FROM_WIN32(ERROR_CIRCULAR_DEPENDENCY)
                ? L"虚拟扬声器回录需要将音频输出设为真实耳机或音箱"
                : L"音频输出断开，正在重连（"+std::to_wstring(unsigned(error))+L"）";queueChanged();return true;
        };
        while(!stop){
            if(!endpointReady){
                const auto time=hostTime();
                if(time<retryAt){std::unique_lock lock(mutex);wake.wait_for(lock,std::chrono::milliseconds(20),[&]{return stop.load();});continue;}
                {std::lock_guard lock(mutex);++state.endpointRetries;}
                if(injectSlowStart&&!startupDelayed){
                    startupDelayed=true;log::info("capture-audio-test","delay owned endpoint startup by 650 ms");
                    std::unique_lock lock(mutex);wake.wait_for(lock,std::chrono::milliseconds(650),[&]{return stop.load();});
                    if(stop)break;
                }
                if(!renderer.start(layout,20.0,excludedEndpoint)){
                    if(renderer.lowLatencyActive())abandonLowBuffer("a step after the low-latency stream was created failed");
                    if(!recoverEndpoint())break;
                    continue;
                }
                lowBufferUnderruns=0;
                endpointReady=true;lastUnderruns=renderer.underruns();controllerUnderruns=lastUnderruns;
                lastUnderrunFrames=renderer.underrunFrames();lastSilenceFrames=renderer.silenceFrames();starvationSince=0;
                {std::lock_guard lock(mutex);state.error.clear();state.outputRecovering=false;state.inputChannels=layout.channels;state.inputChannelMask=layout.mask;const auto output=renderer.outputFormat();state.outputChannels=output.channels;state.outputChannelMask=output.mask;pendingReset=true;}
            }
            // Preference changes invalidate the renderer's endpoint generation
            // without making WASAPI event waits or buffer fills fail. Observe
            // that state on the audio owner, just as file playback does, so
            // capture/streaming can reopen the selected output without a restart.
            if(FAILED(renderer.lastError())){if(!recoverEndpoint())break;continue;}
            renderer.setGain(gain);
            // Wait before collecting callbacks, so PCM arriving during the
            // endpoint wait is available for this fill instead of padded silence.
            if(renderer.started()&&!endpointEventReady){if(!renderer.waitForEvent()){if(!recoverEndpoint())break;continue;}endpointEventReady=true;}
            Chunk chunk;bool reset=false,syncChanged=false;double vPts=0,vHost=0,ingress=0;bool video=false;int64_t arrival=0;
            std::optional<int64_t> vArrival;uint64_t observation=0;double gapMaxMs=0;bool pumped=false;
            std::array<double,32> delays{};size_t delayCount=0;
            double ownHost=0,ownArrival=0;uint64_t ownObservation=0;
            {
                std::unique_lock lock(mutex);
                if(input.empty())wake.wait_for(lock,std::chrono::milliseconds(2));
                if(!input.empty()){chunk=std::move(input.front());input.pop_front();inputBytes-=chunk.bytes.size();convertingBytes=chunk.bytes.size();}
                reset=pendingReset;pendingReset=false;video=haveVideo;vPts=videoPts;vHost=videoHost;
                vArrival=videoArrival;observation=videoObservation;
                ingress=ingressMapping;
                arrival=lastArrival;
                gapMaxMs=pendingGapMaxMs;pendingGapMaxMs=0;
                delayCount=pendingDelayCount;delays=pendingDelays;pendingDelayCount=0;
                ownHost=ownVideoHost;ownArrival=ownVideoArrival;ownObservation=ownVideoObservation;
            }
            if(mode!=appliedMode||offset!=appliedOffset){
                syncChanged=true;reset=true;appliedMode=mode;appliedOffset=offset;
                log::info("capture-audio-sync",std::format("mode={} offsetMs={} reanchor=explicit-audio-setting",appliedMode,appliedOffset));
            }
            if(syncChanged&&!clearCorrection()){fail(L"音频同步补偿重置失败");break;}
            if(reset||chunk.discontinuity){
                syncTarget.reset();syncEstimate={};lastVideoObservation=0;
                if(fastRecover){videoDelay.reset();controller.reset(double(hostTime())/10000);ratioArming.reset();arrivalDrift.rebase(double(hostTime())/10000);}
                noteHardReset();renderer.fadeAndReset(*this,stop);clearPcm();swr_close(swr);
                if(swr_init(swr)<0){fail(L"音频重采样重置失败");break;}
                const int prepared=rateCorrection.prepare(swr,appliedMode==0);
                if(prepared<0){log::error("capture-audio",std::format("prepare compensation failed code={}",prepared));fail(L"音频补偿初始化失败");break;}
                if(!clearCorrection()){fail(L"音频漂移校正重置失败");break;}
                std::lock_guard lock(mutex);++state.resets;
            }
            if(!chunk.bytes.empty()){
                const int inputFrames=int(chunk.bytes.size()/format.nBlockAlign);
                const auto delay=swr_get_delay(swr,format.nSamplesPerSec);
                const int capacity=swr_get_out_samples(swr,inputFrames);
                if(capacity<=0||capacity>int(kAudioRate)){log::error("capture-audio","invalid converted block capacity");fail(L"音频转换块大小无效");break;}
                std::vector<float> converted(size_t(capacity)*layout.channels);
                uint8_t* dst[]={reinterpret_cast<uint8_t*>(converted.data())};const uint8_t* src[]={chunk.bytes.data()};
                std::vector<int16_t> normalized16;
                std::vector<int32_t> normalized32;
                std::vector<int32_t> packed24;
                uint64_t invalidPadding=0;
                const unsigned paddingBits=format.wBitsPerSample-validBits;
                const uint32_t paddingMask=paddingBits?((uint32_t(1)<<paddingBits)-1u):0u;
                if(!floating&&validBits<format.wBitsPerSample&&format.wBitsPerSample==16){
                    normalized16.resize(size_t(inputFrames)*layout.channels);
                    for(size_t i=0;i<normalized16.size();++i){
                        uint16_t raw=0;memcpy(&raw,chunk.bytes.data()+i*2,sizeof(raw));
                        if(raw&paddingMask)++invalidPadding;raw=static_cast<uint16_t>(raw&~paddingMask);
                        memcpy(&normalized16[i],&raw,sizeof(raw));
                    }
                    src[0]=reinterpret_cast<const uint8_t*>(normalized16.data());
                }else if(!floating&&validBits<format.wBitsPerSample&&format.wBitsPerSample==32){
                    normalized32.resize(size_t(inputFrames)*layout.channels);
                    for(size_t i=0;i<normalized32.size();++i){
                        uint32_t raw=0;memcpy(&raw,chunk.bytes.data()+i*4,sizeof(raw));
                        if(raw&paddingMask)++invalidPadding;raw&=~paddingMask;
                        memcpy(&normalized32[i],&raw,sizeof(raw));
                    }
                    src[0]=reinterpret_cast<const uint8_t*>(normalized32.data());
                }else if(!floating&&format.wBitsPerSample==24){
                    // WAVEFORMATEXTENSIBLE PCM stores valid bits left-aligned
                    // in the byte container. Expand the signed 24-bit sample
                    // to the high 24 bits of S32 for libswresample.
                    packed24.resize(size_t(inputFrames)*layout.channels);
                    for(size_t i=0;i<packed24.size();++i){
                        const auto* p=chunk.bytes.data()+i*3;uint32_t raw=uint32_t(p[0])|uint32_t(p[1])<<8|uint32_t(p[2])<<16;
                        if(paddingMask&&((raw&0xFFFFFFu)&paddingMask))++invalidPadding;raw&=0xFFFFFFu&~paddingMask;
                        const uint32_t expanded=raw<<8;memcpy(&packed24[i],&expanded,sizeof(expanded));
                    }
                    src[0]=reinterpret_cast<const uint8_t*>(packed24.data());
                }
                const int count=swr_convert(swr,dst,capacity,src,inputFrames);
                if(count<0){log::error("capture-audio",std::format("convert failed code={}",count));fail(L"音频转换失败");break;}
                const auto stats=inspectCapturePcm(converted.data(),size_t(count)*layout.channels);
                recording.converted(converted.data(),size_t(count)*layout.channels);
                {
                    std::lock_guard lock(mutex);
                    state.invalidPaddingSamples+=invalidPadding;state.nonFiniteSamples+=stats.nonFinite;
                    state.overRangeSamples+=stats.overRange;state.inputPeak=std::max<double>(state.inputPeak,stats.peak);
                }
                const auto sampleLogTime=hostTime();
                heldPadding+=invalidPadding;heldNonFinite+=stats.nonFinite;heldOverRange+=stats.overRange;
                if(invalidPadding||stats.nonFinite||stats.overRange)heldPeak=std::max<double>(heldPeak,stats.peak);
                if((heldPadding||heldNonFinite||heldOverRange)&&sampleLogTime>=nextPeakLog){
                    // Float PCM above unity is legitimate here (CaptureAudioDsp.h), and a
                    // hot source repeats it all session: a warning twice a second flushed
                    // the log and replaced the latest problem each time (field log
                    // 2026-10-26). The first report and any padding/non-finite samples stay
                    // warnings; over-range alone is summarised every 30 s.
                    const auto text=std::format("invalidPadding={} nonFinite={} overRange={} convertedPeak={:.6f} blockAgc=0 format={}Hz/{}bit validBits={}{}",
                        heldPadding,heldNonFinite,heldOverRange,heldPeak,format.nSamplesPerSec,format.wBitsPerSample,validBits,sampleReported?" (since the last report)":"");
                    if(!sampleReported||heldPadding||heldNonFinite)log::warn("capture-audio-samples",text);
                    else log::info("capture-audio-samples",text);
                    sampleReported=true;nextPeakLog=sampleLogTime+300000000;
                    heldPadding=heldNonFinite=heldOverRange=0;heldPeak=0;
                }
                const double start=chunk.pts-1000.0*delay/format.nSamplesPerSec;
                const double end=chunk.pts+1000.0*(inputFrames-swr_get_delay(swr,format.nSamplesPerSec))/format.nSamplesPerSec;
                if(reset||chunk.discontinuity)log::info("capture-audio-reset",std::format("mode={} pts={} delayBefore={} delayAfter={} input={} output={}",appliedMode,chunk.pts,delay,swr_get_delay(swr,format.nSamplesPerSec),inputFrames,count));
                if(haveHead&&std::abs(start-pcmTimeline.at(double(pcmTail)).value_or(start))>50){
                    if(fastRecover)arrivalDrift.rebase(double(hostTime())/10000);
                    noteHardReset();renderer.fadeAndReset(*this,stop);clearPcm();
                    std::lock_guard lock(mutex);++state.resets;
                }
                {
                    std::lock_guard lock(mutex);convertingBytes=0;
                    if(pendingReset){queueChanged();continue;}
                    if(queuedMs()+1000.0*count/kAudioRate>maxQueuedMs){
                        input.clear();inputBytes=0;clearPcmLocked();pendingReset=true;++state.overflows;
                    }else{
                        if(!haveHead){headPts=start;haveHead=true;}
                        pcmTimeline.append(pcmTail,count,start,end);pcmTail+=count;
                        pcm.append(converted.data(),converted.data()+size_t(count)*layout.channels);
                    }
                    queueChanged();
                }
            }
            {
                std::lock_guard lock(mutex);
                // Drain callback blocks already available before waiting for
                // another endpoint event; otherwise silence can build a backlog.
                // Before (re)anchoring, include the whole bounded input backlog
                // so expiry below can remove old sound after a slow device open.
                if(!input.empty()&&(!renderer.started()||1000.0*(pcm.size()/layout.channels)/kAudioRate<renderer.capacityMs()+10))continue;
            }
            // Both streams use graph PTS. Relate the latest displayed video PTS
            // to host time; the endpoint's own queued frames are not added again.
            const double now=double(hostTime())/10000;
            const bool fresh=video&&now>=vHost&&now-vHost<500;
            if(appliedMode==0&&fresh&&observation!=lastVideoObservation){
                const bool previousFallback=syncEstimate.fallback;
                syncEstimate=syncTarget.observe(vHost-vPts-ingress,vHost,vArrival?std::optional<double>(double(*vArrival)/10000):std::nullopt);
                if(fastRecover)videoDelay.observe(vHost,vHost-vPts);
                lastVideoObservation=observation;
                if(previousFallback!=syncEstimate.fallback)
                    log::warn("capture-audio-clock",std::format("fallback={} rawMs={:.3f} localVideoMs={:.3f} acceptedMs={:.3f} basis=matched-original-arrival hardwareOffsetUnmeasured=1",syncEstimate.fallback,syncEstimate.rawMs,syncEstimate.localMs,syncEstimate.targetMs));
            }
            if(!fresh)syncTarget.invalidate();
            double requested=appliedMode==0?syncEstimate.targetMs:appliedMode==1?double(appliedOffset):0;
            if(fastRecover&&appliedMode==0&&arrival){
                // Follow the median presentation delay plus how far the audio PTS moved from arrival
                // time since the session's start (clock drift, burst re-anchors): AudioLatencyController.h.
                const double drift=arrivalDrift.observe(now,ingress);
                if(const auto delay=videoDelay.value(now))requested=*delay+drift-ingress;
            }
            // Own clock: once a shown frame came with its arrival time, the picture term is that local delay
            // (moving at most 4 ms/s while audio plays); until then the rule above stands.
            if(ownClock&&appliedMode==0){
                if(ownObservation!=lastOwnObservation){ownTarget.observeVideo(ownHost,ownArrival);lastOwnObservation=ownObservation;}
                if(ownTarget.known())requested=ownTarget.update(now,renderer.started());
            }
            const bool clockFresh=fresh||(ownClock&&appliedMode==0&&ownTarget.known());
            const double maxDelay=appliedMode==0?maxAutoDelayMs:250.0;
            const double target=std::clamp(requested,0.0,maxDelay);
            // Adaptive: the reserve above today's adds the same delay to the schedule (0 on a clean link). It
            // sets the prefill after a re-anchor; the rate correction keeps today's reserve, so lateness that
            // gaps add on top of the schedule is still removed (AudioPathModel.h, round 3).
            const bool playoutOn=(adaptive||smartlink)&&appliedMode==0;
            const double mappingExtra=playoutOn?playout.extraMs():0.0;
            const double mapping=ingress+target+mappingExtra;
            // A reserve change is planned, not trouble: out of the reset tests until the trim has worked it
            // off (ReserveChangeAllowance, AudioLatencyController.h). Always 0 with the reserve unchanged.
            if(lastReset!=allowanceAnchor){allowance.anchor(mappingExtra);allowanceAnchor=lastReset;}
            const bool limited=requested<0||requested>maxDelay||(appliedMode==0&&syncEstimate.limited);
            // A temporary video rebuild must not stop a healthy capture audio
            // clock.  The next presented video sample will refresh the
            // mapping; a real PCM discontinuity is handled above instead.
            bool justStarted=false;
            // The capture callback is negotiated at 10ms, while shared-mode
            // WASAPI commonly returns a ~22ms endpoint buffer. Starting with
            // only one callback leaves half of that endpoint exposed to
            // scheduler jitter. Keep one full 20ms safety window for capture;
            // this is startup/re-anchor buffering, not a claimed end-to-end
            // latency measurement.
            // Low buffer: the endpoint is shorter, but PCM still arrives in 10 ms Opus blocks polled every
            // 2 ms, so the reserve stays at least 14 ms (estimate, not measured).
            const double startupPrefillMs=lowBuffer?std::clamp(renderer.capacityMs(),14.0,20.0):std::min(renderer.capacityMs(),20.0);
            double reserveMs=startupPrefillMs;
            if(smartlink&&hostTime()>=nextSmartLink){
                // A few times per second: the decision (fresh + apply + a target, else 0 = as without SmartLink)
                // and the buffer report for SmartLink's next observation window.
                nextSmartLink=hostTime()+2500000;
                const int64_t nowMs=hostTime()/10000;const auto shared=remoteplay::smartlink::latestShared();
                smartlinkAskMs=remoteplay::smartlink::isFresh(shared,nowMs)&&shared.mode==remoteplay::smartlink::Mode::Apply?double(shared.decision.audioTargetMs):0.0;
                double buffered=0;{std::lock_guard lock(mutex);buffered=queuedMs();}
                remoteplay::smartlink::publishAudioFeed(buffered+renderer.bufferedMs(),int64_t(renderer.underruns()));
            }
            if(playoutOn){playout.setBase(startupPrefillMs);if(gapMaxMs>0)playout.arrivalGap(now,gapMaxMs);for(size_t i=0;i<delayCount;++i)playout.arrivalDelay(delays[i]);playout.request(smartlinkAskMs);reserveMs=playout.update(now);}
            if(!renderer.started()&&haveHead&&1000.0*(pcm.size()/layout.channels)/kAudioRate>=reserveMs&&(appliedMode!=0||clockFresh)){
                // Live recovery discards expired sound rather than replaying
                // an obsolete half-second after a GPU stall or graph reset.
                const size_t prefill=size_t(std::ceil(reserveMs*kAudioRate/1000));
                const size_t expired=std::min(pcm.size()/layout.channels-prefill,size_t(std::max(0.0,(now-mapping-headPts-5)*kAudioRate/1000)));
                {std::lock_guard lock(mutex);discardPcm(expired);state.recoveryDiscardedFrames+=expired;}
                if(expired)log::info("capture-audio-reanchor",std::format("expiredFrames={} expiredMs={:.3f} targetMs={:.3f} reason=startup-or-recovery",expired,1000.0*expired/kAudioRate,target));
                const bool due=now>=mapping+headPts;
                if(due&&!pcm.empty()){
                    if(!renderer.startAnchored(*this)){if(!recoverEndpoint())break;continue;}
                    justStarted=true;endpointEventReady=false;
                    lastReset=hostTime();filteredError=correctionPpm=0;nextCorrection=lastReset+2500000;
                }
            }
            if(renderer.started()&&!justStarted){
                // Test only: release this session's endpoint, never change a
                // system device or interfere with another application's audio.
                if(injectEndpointLoss&&!injected&&++endpointPumps==60){injected=true;log::warn("capture-audio-test","inject owned endpoint loss");if(!recoverEndpoint())break;continue;}
                double pts=-1;if(!renderer.pumpOnce(*this,&pts,false)){if(!recoverEndpoint())break;continue;}
                endpointEventReady=false;pumped=true;
                const auto underruns=renderer.underruns();
                const auto underrunFrames=renderer.underrunFrames();
                const auto silenceFrames=renderer.silenceFrames();
                if(renderer.lowLatencyActive()&&underruns>lastUnderruns&&hostTime()-arrival<200000&&++lowBufferUnderruns>=kLowBufferUnderrunLimit){
                    abandonLowBuffer("repeated underruns while audio was arriving");
                    if(!recoverEndpoint())break;
                    retryAt=hostTime();continue;
                }
                if(underruns>lastUnderruns){
                    if(statsOn)for(uint64_t i=lastUnderruns;i<underruns;++i)statsWindow.underrunStart();
                    if(adaptive&&appliedMode==0)playout.underrun(double(hostTime())/10000);
                }
                if(underruns>lastUnderruns||underrunFrames>lastUnderrunFrames||
                   (starvationSince&&renderer.bufferedMs()==0&&renderer.emptyPulls()>lastEmptyPulls)){
                    const auto underrunNow=hostTime();
                    if(!starvationSince)starvationSince=underrunNow;
                    const double starvationMs=double(underrunNow-starvationSince)/10000.0;
                    if(underruns==1||(underruns%16)==0||starvationMs>=30.0)
                        log::warn("capture-audio-underrun",std::format("events={} deltaEvents={} missingFrames={} silenceFrames={} starvationMs={:.3f} inputAgeMs={:.3f} endpointMs={:.3f}",underruns,underruns-lastUnderruns,underrunFrames-lastUnderrunFrames,silenceFrames-lastSilenceFrames,starvationMs,double(underrunNow-arrival)/10000.0,renderer.bufferedMs()));
                    if(underrunNow-starvationSince>=liveUnderrunGrace100ns&&underrunNow-arrival>=liveUnderrunGrace100ns){
                        // A single missed callback is kept as controlled
                        // silence. Persistent starvation gets a bounded fade
                        // and a fresh PCM/PTS anchor instead of a hard click.
                        noteHardReset();const auto fade=renderer.fadeAndReset(*this,stop);
                        clearPcm();swr_close(swr);
                        if(swr_init(swr)<0){fail(L"音频欠载恢复失败");break;}
                        if(!clearCorrection()){fail(L"音频漂移校正重置失败");break;}
                        lastReset=hostTime();starvationSince=0;endpointEventReady=false;
                        std::lock_guard lock(mutex);++state.resets;
                        log::warn("capture-audio-underrun",std::format("reanchor result={} afterMs={:.3f} underruns={} missingFrames={}",int(fade),starvationMs,underruns,underrunFrames));
                    }
                }else if(starvationSince){
                    const double recoveredMs=double(hostTime()-starvationSince)/10000.0;
                    if(recoveredMs>=5.0)
                        log::info("capture-audio-underrun",std::format("recovered before reanchor starvationMs={:.3f}",recoveredMs));
                    starvationSince=0;
                }
                lastUnderruns=underruns;lastUnderrunFrames=underrunFrames;lastSilenceFrames=silenceFrames;
                lastEmptyPulls=renderer.emptyPulls();
                // Large video-delay changes need a bounded re-anchor. Never
                // chase every jitter sample by stopping the audio endpoint.
                const auto observed=hostTime();const double audioPts=renderer.mediaTimeMs();
                if(fastRecover&&appliedMode==0){
                    // Every endpoint period instead of every 250 ms (AudioLatencyController.h).
                    const double nowMs=double(observed)/10000;
                    AudioLatencyController::Input in;in.nowMs=nowMs;in.reserveMs=startupPrefillMs;
                    if(clockFresh&&std::isfinite(audioPts)){in.errorMs=audioPts-(nowMs-mapping);lastErrorMs=*in.errorMs;in.plannedMs=allowance.update(mappingExtra,*in.errorMs);}
                    {std::lock_guard lock(mutex);in.endpointMs=renderer.bufferedMs();in.queuedMs=queuedMs()+in.endpointMs;}
                    in.gap=underruns>controllerUnderruns;controllerUnderruns=underruns;
                    const auto decision=controller.update(in);
                    if(decision.reset){
                        noteHardReset();renderer.fadeAndReset(*this,stop);lastReset=hostTime();filteredError=correctionPpm=0;
                        if(!clearCorrection()){fail(L"音频漂移校正重置失败");break;}
                        controller.reset(nowMs);
                        std::lock_guard lock(mutex);++state.resets;
                    }else{
                        correctionPpm=decision.ratioPpm;
                        const int delta=int(std::llround(correctionPpm*kAudioRate/1000000));
                        // swresample ends a compensation after its 48000-sample distance: set it again
                        // when it changes and every 250 ms while it is not zero (as the original path).
                        if(ratioArming.due(nowMs,delta)){
                            const int result=rateCorrection.set(swr,delta,kAudioRate);
                            if(result<0){log::error("capture-audio",std::format("drift compensation failed code={}",result));fail(L"音频漂移校正失败");break;}
                        }
                        if(decision.dropMs>0){
                            const size_t fade=size_t(std::lround(controller.config().crossfadeMs*kAudioRate/1000));
                            auto toFrames=[](double ms){return size_t(std::floor(ms*kAudioRate/1000));};
                            const bool gapCut=controller.afterGap(nowMs)&&decision.loudDropMs>=decision.dropMs;
                            size_t removed=0;bool quiet=false;
                            {
                                std::lock_guard lock(mutex);
                                if(gapCut)removed=dropHeadLocked(toFrames(decision.dropMs),fade,0); // masked by the gap: no scan
                                else{
                                    removed=dropHeadLocked(toFrames(decision.dropMs),fade,controller.config().quietRms);quiet=removed>0;
                                    if(!removed&&decision.loudDropMs>0)removed=dropHeadLocked(toFrames(decision.loudDropMs),fade,0);
                                }
                                state.recoveryDiscardedFrames+=removed;
                            }
                            if(removed)controller.dropped(nowMs,1000.0*double(removed)/kAudioRate,quiet,gapCut);
                        }
                        std::lock_guard lock(mutex);state.driftCorrectionPpm=correctionPpm;
                    }
                }else if(appliedMode==0&&clockFresh&&std::isfinite(audioPts)&&observed>=nextCorrection){
                    const double error=audioPts-(double(observed)/10000-mapping);
                    filteredError=.75*filteredError+.25*error;nextCorrection=observed+2500000;
                    if(observed-lastReset>10000000&&std::abs(error-allowance.update(mappingExtra,error))>60){
                        noteHardReset();renderer.fadeAndReset(*this,stop);lastReset=hostTime();filteredError=correctionPpm=0;
                        if(!clearCorrection()){fail(L"音频漂移校正重置失败");break;}
                        std::lock_guard lock(mutex);++state.resets;
                    }else{
                        const double targetPpm=std::clamp(filteredError*250.0,-5000.0,5000.0);
                        // Include all pending source PCM plus the endpoint's
                        // real padding after this write. A presentation target
                        // below this reserve is physically unattainable without
                        // starving playback; do not squeeze out those samples.
                        {std::lock_guard lock(mutex);correctionQueuedMs=queuedMs()+renderer.bufferedMs();}
                        const double requestedPpm=correctionPpm+std::clamp(targetPpm-correctionPpm,-250.0,250.0);
                        correctionPpm=captureSafeCorrectionPpm(targetPpm,correctionPpm,correctionQueuedMs,startupPrefillMs);
                        correctionReserveLimited=correctionPpm>requestedPpm+.01;
                        const int delta=int(std::llround(correctionPpm*kAudioRate/1000000));
                        {
                            const int result=rateCorrection.set(swr,delta,kAudioRate);
                            if(result<0){log::error("capture-audio",std::format("drift compensation failed code={}",result));fail(L"音频漂移校正失败");break;}
                        }
                        std::lock_guard lock(mutex);state.driftCorrectionPpm=correctionPpm;
                    }
                }
            }
            bool logDue=false;double logQueue=0,logEndpoint=0,logPpm=0;uint64_t logUnderruns=0,logResets=0;AudioStatsWindow::Snapshot logWindow;
            {
                std::lock_guard lock(mutex);state.available=true;state.running=renderer.started();state.limited=limited;
                queueChanged();
                state.compensationMs=target;state.underruns=renderer.underruns();
                state.syncClockFallback=appliedMode==0&&syncEstimate.fallback;
                state.rawCompensationMs=syncEstimate.rawMs;state.localVideoDelayMs=syncEstimate.localMs;
                state.underrunFrames=renderer.underrunFrames();state.silenceFrames=renderer.silenceFrames();
                state.emptyPulls=renderer.emptyPulls();state.recoveryFades=renderer.recoveryFades();
                state.clockStalledGaps=renderer.clockStalledGaps();
                state.endpointBufferedMs=renderer.bufferedMs();
                if(statsOn&&pumped){statsWindow.queue(state.bufferedMs+state.endpointBufferedMs,std::max(target+(playoutOn?playout.extraMs():0.0),reserveMs));statsWindow.padding(renderer.paddingBeforeMs());}
                const auto audioPts=renderer.mediaTimeMs();
                const double observedNow=double(hostTime())/10000;
                state.skewMs=fresh&&std::isfinite(audioPts)?std::optional<double>(audioPts-(state.syncClockFallback?observedNow-mapping:vPts+observedNow-vHost)):std::nullopt;
                if(experimentLog&&hostTime()>=nextExperimentLog){
                    // Copied under the mutex; formatted and logged after it (review of round 3).
                    nextExperimentLog=hostTime()+100000000;logDue=true;
                    logQueue=state.bufferedMs;logEndpoint=state.endpointBufferedMs;logPpm=state.driftCorrectionPpm;logUnderruns=state.underruns;logResets=state.resets;
                    if(statsOn||smooth||adaptive||smartlink){
                        for(uint64_t now3=renderer.smoothTails();tailsSeen<now3;++tailsSeen)statsWindow.tail();
                        logWindow=statsWindow.take();popsTotal+=logWindow.pops;
                        logWindow.gapP95=arrivalGaps.quantile(.95);logWindow.gapMax=arrivalGaps.max();arrivalGaps.clear();
                    }
                }
                if(hostTime()>=nextSyncLog){
                    nextSyncLog=hostTime()+20000000;
                    if(appliedMode==0)log::info("capture-audio-reserve",std::format("queuedAtCorrectionMs={:.3f} minimumMs={:.3f} rateLimited={} correctionPpm={:.1f} (real scheduling reserve, not extra video delay)",correctionQueuedMs,startupPrefillMs,correctionReserveLimited,correctionPpm));
                    if(vArrival)log::info("capture-audio-target",std::format("mode={} rawMs={:.3f} localVideoMs={:.3f} acceptedMs={:.3f} fallback={} fresh={} rawSkewMs={:.3f} presentation=original inputArrival100ns={}",appliedMode,syncEstimate.rawMs,syncEstimate.localMs,target,state.syncClockFallback,fresh,fresh&&std::isfinite(audioPts)?audioPts-(vPts+observedNow-vHost):-999,*vArrival));
                    log::info("live-audio-sync",std::format("videoPtsMs={:.3f} videoHostMs={:.3f} audioIngressMapMs={:.3f} compensationMs={:.3f} pcmMs={:.3f} endpointMs={:.3f} skewMs={:.3f} correctionPpm={:.1f} resets={} underruns={} underrunFrames={} silenceFrames={} emptyPulls={} recoveryFades={} inputBlockMs={:.3f} inputIntervalMs={:.3f} inputBlocks={} format={}Hz/{}bit validBits={} convertedPeak={:.5f} overRange={} clipped={} (local clock alignment, not GPU execution time)",vPts,vHost,ingress,target,state.bufferedMs,state.endpointBufferedMs,state.skewMs.value_or(-999),state.driftCorrectionPpm,state.resets,state.underruns,state.underrunFrames,state.silenceFrames,state.emptyPulls,state.recoveryFades,state.inputBlockMs,state.inputIntervalMs,state.inputBlocks,state.inputSampleRate,state.inputContainerBits,state.inputValidBits,state.inputPeak,state.overRangeSamples,state.clippedSamples));
                }
            }
            if(logDue){
                // Pops (contract: underrun starts + hard resets) and clicks (gaps that began on a real sample with no
                // fade) since the stream started; quantiles over this 10 s window (AudioPopGuard.h).
                const auto& stats=controller.stats();const auto driftPpm=arrivalDrift.driftPpm();
                std::string round3;
                if(statsOn||smooth||adaptive||smartlink){
                    static constexpr const char* sources[]={"base","own","smartlink"};
                    round3=std::format(" pops={} clicks={} concealed={} underrunStarts={} hardResets={} tails={} queueP50={:.1f} queueP95={:.1f} queueMin={:.1f} gapP95={:.1f} gapMax={:.1f} paddingMin={:.1f} smooth={} adaptive={} playoutTargetMs={:.1f} playoutSource={} smartlinkAskMs={:.0f} aboveTargetPct={:.1f} trimPpm={:.0f}",
                        popsTotal,renderer.unfadedGaps(),concealed.load(),logWindow.underrunStarts,logWindow.hardResets,logWindow.tails,logWindow.queueP50,logWindow.queueP95,logWindow.queueMin,logWindow.gapP95,logWindow.gapMax,logWindow.paddingMin,
                        smooth?1:0,adaptive?1:0,playoutOn?playout.targetMs():reserveMs,playoutOn?sources[playout.source()]:"base",smartlinkAskMs,logWindow.aboveTargetPct,logPpm);
                }
                const std::string own=ownClock?std::format(" ownClock=1 ownTargetMs={:.1f} ownMedianMs={:.1f} ownFrames={} ownRejected={}",ownTarget.targetMs(),ownTarget.medianMs(),ownTarget.accepted(),ownTarget.rejected()):std::string();
                log::info("remoteplay-audio",std::format("queueMs={:.1f} endpointMs={:.1f} delayMs={:.1f} targetMs={:.1f} errorMs={:.1f} driftPpm={} ratioPpm={:.0f} underruns={} resets={} deviceChanges={} drops quiet={} loud={} afterGap={} droppedMs={:.1f} lowBuffer={} bufferMs={:.2f} fastRecover={}{}{} (audio owner estimates, not a measurement at the speaker)",
                    logQueue,logEndpoint,logQueue+logEndpoint,target,lastErrorMs,
                    driftPpm?std::format("{:.0f}",*driftPpm):std::string("n/a"),logPpm,logUnderruns,logResets,deviceChanges,
                    stats.quietDrops,stats.loudDrops,stats.gapDrops,stats.droppedMs,renderer.lowLatencyActive()?"active":lowBuffer?"fallback":"off",renderer.capacityMs(),fastRecover?1:0,round3,own));
            }
        }
        renderer.shutdown();std::lock_guard lock(mutex);state.available=false;state.running=false;state.skewMs.reset();state.endpointBufferedMs=0;
    }
};
CaptureAudioSession::CaptureAudioSession():p_(std::make_unique<Impl>()){}
CaptureAudioSession::~CaptureAudioSession(){stop();}
void CaptureAudioSession::setInputBitstream(std::wstring kind){
    std::lock_guard lock(p_->mutex);
    p_->state.inputBitstream=std::move(kind);
}
bool CaptureAudioSession::configure(const WavePcmFormat& parsed){
    if(p_->thread.joinable()||!parsed.layout.valid()||!parsed.validBits)return false;
    p_->format=parsed.wave;p_->layout=parsed.layout;p_->validBits=parsed.validBits;p_->floating=parsed.floating;
    p_->recording.configure(parsed.wave.nSamplesPerSec,parsed.layout.channels,parsed.wave.wBitsPerSample,parsed.validBits,parsed.floating);
    {
        std::lock_guard lock(p_->mutex);
        p_->state.inputChannels=parsed.layout.channels;p_->state.inputChannelMask=parsed.layout.mask;
        p_->state.inputSampleRate=parsed.wave.nSamplesPerSec;p_->state.inputContainerBits=parsed.wave.wBitsPerSample;
        p_->state.inputValidBits=parsed.validBits;p_->state.inputFloating=parsed.floating;
    }
    log::info("capture-audio-format",std::format("selected channels={} mask=0x{:X} rate={} containerBits={} validBits={} floating={} blockAlign={} avgBytesPerSec={}",parsed.layout.channels,parsed.layout.mask,parsed.wave.nSamplesPerSec,parsed.wave.wBitsPerSample,parsed.validBits,parsed.floating?1:0,parsed.wave.nBlockAlign,parsed.wave.nAvgBytesPerSec));
    return true;
}
bool CaptureAudioSession::configure(const WAVEFORMATEX& f,size_t bytes){
    WavePcmFormat parsed;
    if(!parseWavePcm(&f,bytes,parsed))return false;
    return configure(parsed);
}
bool CaptureAudioSession::start(std::wstring excludedEndpoint){
    if(!p_->format.nBlockAlign||p_->thread.joinable())return false;
    {std::lock_guard lock(p_->mutex);p_->input.clear();p_->inputBytes=p_->convertingBytes=0;p_->clearPcmLocked();p_->haveHead=p_->haveVideo=p_->haveIngress=p_->pendingReset=false;p_->lastArrival=0;p_->state={};p_->state.inputChannels=p_->layout.channels;p_->state.inputChannelMask=p_->layout.mask;p_->state.inputSampleRate=p_->format.nSamplesPerSec;p_->state.inputContainerBits=p_->format.wBitsPerSample;p_->state.inputValidBits=p_->validBits;p_->state.inputFloating=p_->floating;}
    p_->stop=false;
    p_->excludedEndpoint=std::move(excludedEndpoint);
    try{p_->thread=std::thread([this]{try{p_->run();}catch(const std::exception& e){log::error("capture-audio",std::format("audio thread failed: {}",e.what()));p_->fail(L"音频线程异常，请重新打开采集");}});}
    catch(const std::exception& e){log::error("capture-audio",std::format("audio thread start failed: {}",e.what()));p_->fail(L"无法创建音频线程");return false;}
    return true;
}
void CaptureAudioSession::stop(){p_->stop=true;p_->wake.notify_all();if(p_->thread.joinable())p_->thread.join();std::lock_guard lock(p_->mutex);p_->recording.finish();p_->input.clear();p_->inputBytes=p_->convertingBytes=0;p_->clearPcmLocked();p_->state.bufferedMs=0;p_->state.driftCorrectionPpm=0;}
bool CaptureAudioSession::push(const void* data,size_t bytes,double pts,bool discontinuity){
    auto& p=*p_;if(!data||!p.format.nBlockAlign||bytes%p.format.nBlockAlign||bytes>p.format.nAvgBytesPerSec/2||!std::isfinite(pts))return false;if(!bytes)return true;
    // Stream "s14-present" (engine/PushGapEvidence.h): every block's arrival, for the capture-gap evidence (did the card's
    // audio stop with its picture?). One 64-bit store, no lock.
    engine::pushCardAudioArrivals().push(engine::pushGapClockMs(),discontinuity);
    std::lock_guard lock(p.mutex);
    if(p.stop||(!p.state.error.empty()&&!p.state.outputRecovering))return true;
    const auto arrival=hostTime();
    p.state.inputIntervalMs=p.state.inputBlocks&&!discontinuity?double(arrival-p.lastArrival)/10000:0;
    if(p.statsOn&&p.state.inputIntervalMs>0)p.arrivalGaps.add(p.state.inputIntervalMs);
    if(p.adaptive)p.pendingGapMaxMs=std::max(p.pendingGapMaxMs,p.state.inputIntervalMs);
    p.state.inputBlockMs=1000.0*bytes/p.format.nAvgBytesPerSec;++p.state.inputBlocks;
    p.lastArrival=arrival;
    // A lost output endpoint does not mean the capture device stopped sending.
    // Keep its liveness visible without accumulating stale PCM for replay.
    if(p.state.outputRecovering)return true;
    p.recording.raw(data,bytes);
    if(discontinuity){p.input.clear();p.inputBytes=0;p.pendingReset=true;p.haveVideo=false;}
    if(!p.haveIngress||discontinuity){p.ingressClock.reset();p.haveIngress=true;}
    p.ingressMapping=p.ingressClock.observe(double(p.lastArrival)/10000,pts);
    if(p.adaptive&&!discontinuity){
        const double delay=double(p.lastArrival)/10000-pts-p.ingressMapping;
        if(p.pendingDelayCount<p.pendingDelays.size())p.pendingDelays[p.pendingDelayCount++]=delay;
        else p.pendingDelays.back()=std::max(p.pendingDelays.back(),delay);
    }
    const double blockMs=1000.0*bytes/p.format.nAvgBytesPerSec;
    if(p.queuedMs()+blockMs>Impl::maxQueuedMs){
        p.input.clear();p.inputBytes=0;p.pendingReset=true;++p.state.overflows;p.queueChanged();
        // Only the audio thread can reset its resampler and converted queue.
        // Drop this callback if that outstanding data still consumes the budget.
        if(p.queuedMs()+blockMs>Impl::maxQueuedMs){p.wake.notify_one();return true;}
    }
    Impl::Chunk c;c.bytes.resize(bytes);memcpy(c.bytes.data(),data,bytes);c.pts=pts;c.discontinuity=discontinuity;
    p.inputBytes+=bytes;p.input.push_back(std::move(c));p.queueChanged();p.wake.notify_one();return true;
}
void CaptureAudioSession::videoPresented(double pts,int64_t time,std::optional<int64_t> arrival){std::lock_guard lock(p_->mutex);p_->videoPts=pts;p_->videoHost=double(time)/10000;p_->videoArrival=p_->ownClock?std::optional<int64_t>():arrival;++p_->videoObservation;p_->haveVideo=true;
    // Own clock: the arrival feeds only the own-clock target; the default rule's state sees what it saw before
    // (no arrival for a PS5 frame), so it cannot flip between its two modes on real and generated frames.
    if(p_->ownClock&&arrival){p_->ownVideoHost=double(time)/10000;p_->ownVideoArrival=double(*arrival)/10000;++p_->ownVideoObservation;}}
void CaptureAudioSession::videoReset(bool resetAudio){std::lock_guard lock(p_->mutex);p_->haveVideo=false;if(resetAudio&&p_->mode==0)p_->pendingReset=true;p_->wake.notify_all();}
void CaptureAudioSession::setGain(float value){p_->gain=std::clamp(value,0.0f,1.0f);}
void CaptureAudioSession::setRemotePlayExperiments(bool fastRecover,bool lowBuffer){
    if(p_->thread.joinable())return;
    p_->fastRecover=fastRecover;p_->lowBuffer=lowBuffer;
}
void CaptureAudioSession::setRemotePlayAudioOptions(bool stats,bool smooth,bool adaptive,bool smartlink){
    if(p_->thread.joinable())return;
    p_->statsOn=stats;p_->smooth=smooth;p_->adaptive=adaptive;p_->smartlink=smartlink;
}
void CaptureAudioSession::setRemotePlayOwnClock(bool on){
    if(p_->thread.joinable())return;
    std::lock_guard lock(p_->mutex);p_->ownClock=on;p_->ownVideoObservation=0;
}
void CaptureAudioSession::noteRemotePlayConcealed(uint64_t concealed){p_->concealed.store(concealed);}
void CaptureAudioSession::setSync(unsigned mode,int offset){p_->mode=std::min(mode,2u);p_->offset=std::clamp(offset,-250,250);}
CaptureAudioState CaptureAudioSession::snapshot()const{std::lock_guard lock(p_->mutex);return p_->state;}
}
