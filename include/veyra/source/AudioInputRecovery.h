#pragma once
#include <algorithm>
#include <cstdint>
namespace veyra::source {
// Observe PCM packet progress, including silence packets. Never treat quiet
// audio as a lost input. Times are monotonic milliseconds on the owner thread.
// Every attempt stops the capture graph the video shares with the audio, so
// after kMaxAttempts attempts in a row without one new packet the input is
// given up (exhausted()); disable() stops it outright, for a graph with no PCM
// session to watch (the audio input never connected, or the sound goes to a
// receiver undecoded) and for a reconnect that failed. reset() starts again.
class AudioInputRecovery {
    uint64_t blocks_=0,progressAt_=0,retryAt_=0;unsigned attempts_=0;bool disabled_=false;
public:
    static constexpr unsigned kMaxAttempts=3;
    void reset(uint64_t now){blocks_=0;progressAt_=now;retryAt_=0;attempts_=0;disabled_=false;}
    void disable(){disabled_=true;}
    bool disabled()const{return disabled_;}
    bool exhausted()const{return attempts_>=kMaxAttempts;}
    bool due(uint64_t blocks,uint64_t now){
        if(disabled_)return false;
        if(blocks!=blocks_){blocks_=blocks;progressAt_=now;attempts_=0;retryAt_=0;return false;}
        if(attempts_>=kMaxAttempts)return false;
        if(now<progressAt_||now-progressAt_<3000||now<retryAt_)return false;
        ++attempts_;retryAt_=now+attempts_*1000;return true;
    }
};
}
