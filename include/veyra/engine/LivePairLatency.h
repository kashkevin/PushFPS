#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <vector>

namespace veyra::engine {
// Observed readiness of earlier pairs bounds the phase of the next pair.
// Values are host-clock 100 ns; source PTS differences only supply spacing.
class LivePairLatency {
    struct Sample { int64_t time, delay; };
    std::deque<Sample> samples_;
    int64_t selected_=0;
public:
    // Beyond the 95th percentile of readiness; LiveArrivalSmoother::kLead100ns
    // takes part of it back on callback-anchored capture.
    static constexpr int64_t kMargin100ns=5000;
    void reset(){samples_.clear();selected_=0;}
    // PushFPS: a pair whose real frames A and B stand further apart than the content interval (a console
    // game that held a picture one refresh longer: 50 ms instead of 33 at 30 fps) places a generated frame
    // at `pts` that much further before B, so that pair alone needs more phase: 8.3 ms at 2X. Counted in
    // the readings, two such pairs in a second lifted the 95th percentile, and the phase of every pair for
    // that second (GTA VI on a PS5, 29 November 2026: 30 real frames at 34-36 ms instead of 25-28 after
    // two hitches in a second, 218 of 236 times). This is the part of a pair's need that comes from its own
    // spacing; readings and the kept phase leave it out, and only that pair is given it.
    static int64_t spacingExcess(int64_t a,int64_t b,int64_t pts,int64_t interval){
        const auto spacing=b-a;
        // Slipstream: two intervals apart (a 30 fps game that held a picture for a whole capture slot more)
        // counts with an eighth of an interval for the timestamps' rounding and jitter; 666667 against
        // 2 x 333333 was "more than two intervals" and got nothing.
        if(interval<=0||spacing<=interval+interval/8||spacing>2*interval+interval/8||pts<=a||pts>=b)return 0;
        const auto lead=b-pts;
        return lead-lead*interval/spacing;
    }
    void observe(int64_t now,int64_t requiredDelay){
        if(requiredDelay<=0||requiredDelay>20000000)return;
        while(!samples_.empty()&&(samples_.size()>=64||samples_.front().time<now-10000000))samples_.pop_front();
        samples_.push_back({now,requiredDelay});
    }
    // PushFPS 4.5.1 (admission floor): a pair whose own deadline would come before it can be ready raises
    // the phase to what it needs, never past the limit select() keeps, instead of being turned away. A kept
    // phase that is too small (after a pause with no readings) is corrected by the very next pair.
    int64_t enforceAdmissionFloor(int64_t need,int64_t limit){
        selected_=std::min(std::max(selected_,need),limit);
        return selected_;
    }
    int64_t select(int64_t now,int64_t legacyDelay,int64_t interval,unsigned multiplier,int64_t samplingAllowance=0){
        std::vector<int64_t> current;
        for(const auto& sample:samples_)if(sample.time>=now-10000000)current.push_back(sample.delay);
        if(interval<=0||multiplier<2){selected_=0;return legacyDelay;}
        const auto limit=legacyDelay+samplingAllowance;
        // PushFPS 4.5.1: fewer than 8 readings in the last second (a still picture or a menu has no pairs,
        // skipped pairs are not read) keeps the phase already learned, within the limit. It went back to
        // the whole legacy delay (a frame interval and the processing allowance, 35 to 45 ms at 30 FPS)
        // and came down again by at most half a millisecond a pair, so every pause added that much delay
        // for over a second after the picture moved again. Only reset() (a new source, settings, a hard
        // reset) starts from the legacy delay again. A reading above the kept phase raises it at once, as before.
        if(current.size()<8){
            if(!selected_){selected_=legacyDelay;return selected_;}
            int64_t highest=0;
            for(const auto delay:current)highest=std::max(highest,delay+kMargin100ns);
            selected_=std::min(std::max(selected_,highest),limit);
            return selected_;
        }
        const auto index=(current.size()*95+99)/100-1;
        std::nth_element(current.begin(),current.begin()+index,current.end());
        // 0.5 ms covers wake-up jitter with MMCSS. The allowance lets readiness
        // move the phase past the legacy delay: deduplicated capture, where a
        // later sample can move readiness past a deadline on the continuous
        // content clock, and FG whose own interpolation does not fit in the
        // legacy delay (FgRecoveryBudget::phaseAllowance).
        const auto target=std::min(limit,current[index]+kMargin100ns);
        const auto step=std::min<int64_t>(5000,interval/multiplier/8);
        selected_=std::clamp(selected_?selected_-step:legacyDelay,target,limit);
        return selected_;
    }
};
// PushFPS: the content interval a pair's spacing is compared with. A capture pair's own interval is its
// spacing, so a hitch pair (50 ms at 30 fps) reports 50 and can never be seen as wider than usual. This
// keeps the steady interval: a value within an eighth of it confirms it; a different one is taken only
// after kAdopt pairs in a row agree on it (a game that really changes its frame rate), never for one pair.
class LiveSteadyInterval {
    int64_t steady_=0,candidate_=0;
    unsigned run_=0;
    static bool withinEighth(int64_t a,int64_t b){return a>0&&b>0&&std::abs(a-b)*8<=b;}
public:
    static constexpr unsigned kAdopt=8;
    void reset(){*this=LiveSteadyInterval{};}
    int64_t steady()const{return steady_;}
    int64_t observe(int64_t interval){
        if(interval<=0)return steady_;
        if(!steady_||withinEighth(interval,steady_)){if(!steady_)steady_=interval;run_=0;candidate_=0;return steady_;}
        if(withinEighth(interval,candidate_))++run_;else{candidate_=interval;run_=1;}
        if(run_>=kAdopt){steady_=candidate_;run_=0;candidate_=0;}
        return steady_;
    }
};
// Extra time on a capture-card FG pair's deadlines, on top of the learned phase,
// so that 99 of 100 generated frames are ready by their deadline, never more than
// 1 ms (user, 2026-11-13: automatic, up to 1 ms). The phase sits at the 95th
// percentile of readiness once the callback anchor's lead has taken its margin
// back, so one generated frame in twenty was still in the GPU at its deadline,
// 0.1-0.4 ms late on T911 4K60 NR + DLSS/VFG 2X, and those set the 1% low. This
// learns how much later the late ones are: it rises quickly (0.1 ms a quarter
// second) when frames miss and gives latency back more slowly (0.04 ms) when they
// do not. The first 2 s after a start learn nothing: feature warmup reached 0.9 ms
// there and took 6 s to come back down (T911 run, 2026-11-13). A sample is the slack the frame would have had without the extra; the
// caller passes only frames whose readiness it observed by the deadline, or that
// it saw unfinished after it, never ones it simply looked at late.
class LiveDeadlineMargin {
    struct Sample { int64_t time, slack; };
    std::deque<Sample> samples_;
    int64_t extra_=kStart100ns,nextUpdate_=0,start_=0;
public:
    static constexpr int64_t kStart100ns=2500,kMax100ns=10000,kGuard100ns=500,kRise100ns=1000,kFall100ns=400;
    static constexpr int64_t kUpdate100ns=2500000,kFloor100ns=-20000,kAge100ns=40000000,kWarmup100ns=20000000;
    static constexpr size_t kSamples=240,kMinSamples=100;
    void reset(){samples_.clear();extra_=kStart100ns;nextUpdate_=0;start_=0;}
    int64_t extra()const{return extra_;}
    // deadline already includes `extra`, the margin this pair was given.
    void observe(int64_t now,int64_t deadline,int64_t ready,int64_t extra){
        if(ready<=0||deadline<=0)return;
        if(!start_)start_=now;
        if(now<start_+kWarmup100ns)return;
        // One stall cannot outweigh the rest: no frame counts as more than 2 ms late.
        const auto slack=std::max(kFloor100ns,deadline-extra-ready);
        while(!samples_.empty()&&(samples_.size()>=kSamples||samples_.front().time<now-kAge100ns))samples_.pop_front();
        samples_.push_back({now,slack});
        if(samples_.size()<kMinSamples||now<nextUpdate_)return;
        nextUpdate_=now+kUpdate100ns;
        std::vector<int64_t> values;values.reserve(samples_.size());
        for(const auto& sample:samples_)values.push_back(sample.slack);
        const auto index=values.size()/100;
        std::nth_element(values.begin(),values.begin()+std::ptrdiff_t(index),values.end());
        const auto target=std::clamp(kGuard100ns-values[index],int64_t(0),kMax100ns);
        extra_=target>extra_?std::min(target,extra_+kRise100ns):std::max(target,extra_-kFall100ns);
    }
};
// A capture pair whose FG the budget rejects still shows its real frame at the
// FG phase, so FG can resume without a jump. After a second of nothing but
// rejections that phase only costs latency: VFG High 3X at 4K on an RTX 5070
// (2026-11-13, 30 fps game) had 98% of its pairs rejected and showed 30 fps
// 38-46 ms after the callback, ~2 ms without FG. A held pair shows its real frame
// as soon as it is ready. A pair admitted while held (a budget probe) stays held:
// its generated frames are then past their deadlines and expire unshown, while
// the budget still measures its cost. FG resumes on its phase only after more
// pairs in a row are admitted than one budget probe runs (FgCostSettling: 2
// warmup groups plus up to 4 measured ones); with 3 every probe ended the hold
// on that 3X run, a second on the FG phase every 3-4 s and 1% low 26.8.
// Entering and leaving are one uneven interval each.
class LiveFgRejectionHold {
    int64_t rejectedSince_=0;
    unsigned admittedRun_=0;
    bool held_=false;
public:
    static constexpr int64_t kHold100ns=10000000;
    static constexpr unsigned kResumePairs=8;
    void reset(){*this=LiveFgRejectionHold{};}
    bool held()const{return held_;}
    // One call per capture pair after its FG decision; true: show this pair's
    // real frame without the FG phase.
    bool observe(int64_t now,bool admitted){
        if(admitted){
            rejectedSince_=0;
            if(held_&&++admittedRun_<kResumePairs)return true;
            held_=false;admittedRun_=0;
            return false;
        }
        admittedRun_=0;
        if(!rejectedSince_)rejectedSince_=now;
        if(now-rejectedSince_>=kHold100ns)held_=true;
        return held_;
    }
};
}
