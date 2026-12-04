#pragma once
// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
//
// Evidence crops (stream "s13-hud", 30 Nov 2026): what the crosshair and the generated frames really look like on the
// owner's card, without him having to produce anything. While the picture moves, at most once every 20 s, ONE frame
// group is saved at full resolution as two small crops per picture - 192 x 192 px at the exact centre (the aim point)
// and 256 x 256 px centred at 25 % of the width, 50 % of the height (plain scenery, for the camera-turn work):
//   real frame A, the generator's actual input for A, real frame B, the generator's actual input for B (both after the
//   pre-clean), and every generated frame of the pair twice: as the generator returned it (before the lock and the
//   guard touch it) and as it is handed to the presenter (after them).
// So one look says whether the mark reached the generator (it is in the input crops), or was removed and copies still
// appeared (clean inputs, copies in the raw output), or the compose put something back (raw clean, shown not).
// One file per group in logs\evidence\ in the install folder, raw pixel words with a small header
// (tools/evidence/read_evidence.py turns them into PNG); one [evidence] log line per saved group. Package 19 (stream
// "s14-present", B3; PushEvidenceRules.h pushEvidenceChoose): the side crop is 384 x 384, every moving candidate is scored
// (a still mark at the centre, a fast turn) and kept by quarter-hour block of the session (at most 2 per block, the best)
// under g<seq>-b<block>-s<score>.slev, within kPushEvidenceBudgetBytes = 200 MB (about 33 groups of 5.9 MB at 3X: one per
// quarter hour for 8 hours); over it, earlier sessions' files go first, then the weakest of the fullest other block.
// Package 18 kept a ring of the last 24 groups (about 8 minutes). Nothing is uploaded or sent anywhere.
//
// Cost, by design: the engine thread records at most 2 x (2 + 2 + 2 x generated) small CopyTextureRegion calls for one
// pair every 2 s while it looks for a moving pair (about 0.4 MB per picture; no wait, no map), and nothing else. A
// worker thread maps the read-back buffer once its fence has completed, decides whether the picture moved (mean change
// of the centre crop between A and B) and writes the file. The file's shift is the aim refill's checked motion d of B
// (setShift, PushEvidenceRules.h pushEvidenceShiftSource), else unknown; the off-centre crop's own estimate goes to the
// log line only.
// The capture, engine and present threads never wait for it. Preference pushEvidence (unset = on) turns it off.
// Only for a capture card or a console stream (PushHudSwitches.h evidenceSource): never a piece of a captured screen or
// window, a PC stream or a file. The 20 s spacing and the ring are the process's (a rebuilt graph does not start them
// again). The copies are timed (PushHudTimer evidenceRealMs / evidenceRaw1Ms / evidenceShown1Ms, inside criticalPathMs
// for the pair of a try) and the tries are counted in the [hud-guard] line.
#include "veyra/pipeline/GpuPassUtils.h"
#include "veyra/pipeline/PushEvidenceRules.h"
#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace veyra::pipeline {

struct PushEvidenceShared;   // what the recorder and the worker thread share (PushEvidence.cpp)

// ---- The recorder (one per graph) ----
class PushEvidence {
public:
    PushEvidence();
    ~PushEvidence();
    bool initialize(ID3D12Device* device, uint32_t width, uint32_t height, DXGI_FORMAT format, unsigned outputMode);
    enum Phase : unsigned { None = 0, FrameA = 1, FrameB = 2 };
    // Once per real frame, before anything is recorded for it. generating: this pair shows generated frames.
    Phase beginFrame(int64_t nowMs, bool enabled, bool generating);
    Phase phase() const { return phase_; }
    // The two crops of `texture` (the picture's size and format; left in COMMON) as picture `kind` of the group; time in
    // thousandths of the pair for a generated frame. Nothing unless phase() allows that kind.
    void record(ID3D12GraphicsCommandList* list, StateTracker& tracker, ID3D12Resource* texture, uint32_t kind, uint32_t timeMille = 0);
    // After the real frame's last list was submitted. flags as in the file; a group whose pair generated nothing is dropped.
    void endFrame(uint64_t fence, uint32_t multiplier, uint32_t flags);
    // Stream "s14-xhair": more flags for the group handed in by endFrame and not yet collected (the aim refill's result,
    // known once the frame's record is read back, at the same fence).
    void addFlags(uint32_t flags) { if (awaiting_) flags_ |= flags; }
    // ... and that group's shift: the aim refill's motion d of B, only when the refill ran and d passed its local check
    // (without a call the file's shift stays unknown).
    void setShift(int32_t dx, int32_t dy) { if (awaiting_) { shiftDx_ = dx; shiftDy_ = dy; } }
    // Hands a finished group to the worker (no wait, no map on this thread).
    void collect(uint64_t completedFence);
    uint64_t saved() const;                 // groups this recorder saved
    static uint64_t savedInProcess();       // ... every recorder of the process
    uint64_t tries() const { return tries_; }   // groups begun (each costs the copies of one pair)
    // Tests only: forgets the time of the last saved group (the 20 s spacing is the process's, not the recorder's).
    static void resetProcessStateForTest();
    // Blocks until the worker has let go of this recorder's buffers (close / tests).
    void drain();
    static std::filesystem::path directory();

private:
    std::shared_ptr<PushEvidenceShared> shared_;
    ComPtr<ID3D12Resource> buffer_;
    uint32_t width_ = 0, height_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
    unsigned outputMode_ = 0;
    std::array<PushEvidenceRect, 2> rects_{};
    std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, 2> footprints_{};
    uint64_t imageBytes_ = 0;
    Phase phase_ = None;
    std::vector<std::pair<uint32_t, uint32_t>> images_;
    bool generatedSeen_ = false, awaiting_ = false;
    uint64_t fence_ = 0;
    uint32_t multiplier_ = 0, flags_ = 0;
    int32_t shiftDx_ = kPushEvidenceShiftUnknown, shiftDy_ = kPushEvidenceShiftUnknown;
    int64_t lastTryMs_ = 0;
    uint64_t tries_ = 0;
};

}  // namespace veyra::pipeline
