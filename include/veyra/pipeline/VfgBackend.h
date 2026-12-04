#pragma once
#include <d3d12.h>
#include "veyra/pipeline/PushPredict.h"
#include <memory>
#include <string>

namespace veyra::gfx { class D3D12DeviceContext; }
namespace veyra::pipeline {
class TestVfgBackend;   // TEST ONLY (VEYRA_TEST_FAKE_VFG=1): TestVfgBackend.h
// Stream "s13-turn": rewrites a generated frame's texture right after copyOutput's plain copy of the generator's output
// (PushTurnAssistPass: the frame put back by its share of the pair's dominant shift, skipped on the GPU for a pair that
// is not assisted). texture arrives in COPY_DEST and is left so; generated / current are readable as shader resources
// and copy sources. It may change the list's predication; copyOutput sets its own again afterwards.
struct VfgOutputWriter {
    virtual ~VfgOutputWriter()=default;
    virtual bool write(ID3D12GraphicsCommandList*,ID3D12Resource* texture,unsigned slot,ID3D12Resource* generated,ID3D12Resource* current)=0;
};
// Public NvVFX 1.3 API. SDK metadata is allocated by NVCVImage.dll; no SDK
// headers, models or implementation are vendored into the source repository.
// Borrowed encoded textures stay in the graph's normal FrameLease pool.
class VfgBackend {
public:
    enum class SubmissionState { Pending, Succeeded, Failed };
    VfgBackend();
    ~VfgBackend();
    VfgBackend(const VfgBackend&)=delete;
    VfgBackend& operator=(const VfgBackend&)=delete;
    static std::wstring runtimeDirectory(const std::wstring& runtimeRoot);
    static bool runtimeAvailable(const std::wstring& runtimeRoot);
    // quality 0-5 as engine::EnhancementSettings::vfgQuality; a mixed tier
    // loads a second effect with the second model on the same CUDA stream.
    bool initialize(gfx::D3D12DeviceContext&,const std::wstring& runtimeRoot,
                    unsigned width,unsigned height,DXGI_FORMAT,unsigned multiplier,unsigned quality,
                    bool asynchronousSubmission=false,bool fastFallback=false,bool alignedInput=false);
    bool created() const;
    // Caller transitions encoded texture to COPY_SOURCE and back to COMMON.
    // Submit this list before generate(). Normal frames never CPU-wait here;
    // teardown and exceptional SDK rejection drain work before releasing it.
    // The same list also runs the GPU shot-change test of this pair against
    // the other parity's input (comparePrevious=false when the pair has no
    // valid A, e.g. after a reset); copyOutput() of the pair's subframes is
    // predicated on its result and shows the current input on a cut.
    // sceneFlags (stream "s14-present", T8): kShotChangeFlashRule lets the GPU pair test treat the end of a flash as no cut
    // (core/SceneFlash.h, the rule the CPU analyser applies); kShotChangeConsecutive says this picture directly follows the
    // previous one given. 0 = the test as in Package 18.
    static constexpr unsigned kShotChangeFlashRule=1u,kShotChangeConsecutive=2u;
    // Re-check 1 S5: a timestamp hook around the shot-change pass alone (begin, then end), for its own GPU stage; none = not timed.
    // An aggregate without member initializers, so `PassMark{}` (all null) can be a default argument inside this class.
    struct PassMark{void(*fn)(void* context,ID3D12GraphicsCommandList* list,bool end);void* context;
        void operator()(ID3D12GraphicsCommandList* list,bool end)const{if(fn)fn(context,list,end);}};
    bool capture(ID3D12GraphicsCommandList*,ID3D12Resource*,unsigned parity,bool comparePrevious=true,unsigned sceneFlags=0,PassMark mark={});
    // Signals an OWNED producer fence and queues a GPU wait before copyOutput.
    // Preview offloads the serial CUDA wait/run/signal to a bounded worker;
    // synchronous/export callers retain the immediate SDK rejection verdict.
    // fast: this pair uses the second effect, see fastReady().
    // alone (Package 15): FrameIndex `subframe` without the pair's earlier ones (the one-predicted schedule asks for 2 of 3
    // alone). If the SDK refuses or fails it, the backend stays usable (failed() is not raised) and takePredictRefused()
    // reports it once; VEYRA_TEST_VFG_REJECT_ALONE=1 refuses every such request (a test of that path).
    // aligned (stream "s13-turn"): the pair's second input is alignedBuffer() instead of the buffer capture() wrote
    // (ignored on a reset and when the buffer does not exist). Constant for all subframes of a pair.
    bool generate(unsigned parity,unsigned subframe,unsigned multiplier,bool reset,bool fast=false,bool alone=false,bool aligned=false);
    bool takePredictRefused();
    // Review 1 SHOULD 6 / 7: start the FrameIndex-2-only ladder over at the next such request (from any thread), and the
    // mode the ladder is on now (direct, timestep, index1-then-2, refused).
    void resetAloneLadder();
    PushVfgAloneMode aloneMode() const;
    // A second effect is loaded: a mixed tier's second model, or with fastFallback
    // the next faster model, for pairs the chosen one would finish too late for.
    bool fastReady() const;
    // Poll after the corresponding consumer fence. A submitted copy is not
    // proof that the SDK accepted the generated frame.
    SubmissionState submissionState(unsigned slot) const;
    // writer (stream "s13-turn"): runs after the copy of the generated frame and before the copy of B a cut asks for
    // (so a cut still shows B, whatever the writer wrote).
    // source (Package 19 stream "motion", Detail restore): a buffer of the output buffer's layout (in COMMON) copied in
    // place of the generator's own output buffer, also handed to the writer as the generated frame; null: the output.
    bool copyOutput(ID3D12GraphicsCommandList*,ID3D12Resource*,unsigned slot,VfgOutputWriter* writer=nullptr,ID3D12Resource* source=nullptr);
    // Package 19 stream "motion": the generator's output buffer of a slot (pitch-linear words, inputRowPitch() bytes per
    // row, in COMMON), readable in the list that copies that slot back (after the generator's run for it).
    ID3D12Resource* outputBuffer(unsigned slot) const;
    // Stream "s13-turn": a third shared input buffer (the layout of the two others, UAV-capable, in COMMON) for a pair's
    // aligned second input; null unless initialize() was asked for it and could make it.
    ID3D12Resource* alignedBuffer() const;
    // Package 20 stream "gpu", round 2 (Turn assist switched live): makes the aligned second input now when initialize was
    // not asked for it (true when it exists). Engine thread; before the first pair that asks for an aligned input.
    bool ensureAlignedInput();
    // Package 20 round 3 (review 1 D3): the same in two steps, so that nothing is created on the engine thread:
    // prepareAlignedInput on another thread (Turn assist's build; at most one at a time, while no pair asks for an aligned
    // input), adoptAlignedInput on the engine thread (true when the aligned input exists after it).
    bool prepareAlignedInput();
    bool adoptAlignedInput();
    // True when the GPU pair test decides cuts (false: the SDK's own detection, VEYRA_TEST_VFG_AUTO_SHOT_CHANGE=1).
    bool gpuShotChange() const;
    // Evidence (30 Nov 2026): pairs the GPU shot-change test has called a cut since initialize() (their generated
    // frames are copies of B). The count is copied to a read-back buffer in the list of each test (4 bytes) and read
    // here without waiting: it may lag by a few frames. 0 with the SDK's own detection.
    uint64_t gpuShotChangeCuts() const;
    // Package 15 (one-predicted schedule): the pair's current input B (inputBuffer(parity)) into `texture` (the
    // working size and format, in COPY_DEST; the caller transitions it). onlyOnCut: predicated on the GPU shot-change
    // result of this pair as copyOutput is (skipped unless a cut; nothing at all with the SDK's own detection), so a
    // predicted frame across a cut is B; otherwise unconditional (a predicted frame that could not be recorded).
    bool copyInput(ID3D12GraphicsCommandList*,ID3D12Resource*,unsigned parity,bool onlyOnCut);
    // Test diagnostics only: the shot-change result buffer (null when the SDK's
    // automatic detection is used instead). Between captures it is in
    // D3D12_RESOURCE_STATE_PREDICATION; uint32 layout: cut flag per parity at
    // 0/2, last SAD/histogram/compare per parity at 4/8, cut count at 12.
    ID3D12Resource* shotChangeResultsForTest() const;
    // Stream "predict": the pair's input buffers as capture() leaves them (COMMON, pitch-linear 32-bit words of the
    // encoded format, inputRowPitch() bytes per row): B = inputBuffer(parity), A = inputBuffer(1 - parity). Read-only
    // for the caller, and only after this pair's last copyOutput (CUDA has finished with them then).
    ID3D12Resource* inputBuffer(unsigned parity) const;
    uint32_t inputRowPitch() const;
    void shutdown();
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::unique_ptr<TestVfgBackend> test_;   // TEST ONLY: set by initialize() when VEYRA_TEST_FAKE_VFG=1
};
}
