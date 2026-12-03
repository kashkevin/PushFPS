// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
#include "veyra/pipeline/PushEvidence.h"
#include "veyra/RuntimePaths.h"
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <format>
#include <mutex>
#include <thread>

namespace veyra::pipeline {

namespace {
struct Job {
    ComPtr<ID3D12Resource> buffer;
    PushEvidenceHeader header;
    std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, 2> footprints{};
    uint64_t imageBytes = 0;
    bool tenBit = false;
    int64_t timeMs = 0;   // the group's time on the recorder's clock (beginFrame's nowMs)
};
}  // namespace

struct PushEvidenceShared {
    std::mutex mutex;
    std::condition_variable idle;
    unsigned jobs = 0;                    // handed to the worker and not finished
    std::atomic<uint64_t> saved{0};
    std::atomic<bool> busy{false};        // the worker holds this recorder's buffer
};

namespace {
// Review 1 SHOULD 3 (b): per process, not per graph (a rebuilt graph has a new recorder). The time of the last group
// that was written or could not be written (the 20 s spacing counts from either, so a folder that cannot be written is
// not tried every 2 s), the groups saved, and whether the one warning about a failing write has been given.
std::atomic<int64_t> gLastSavedMs{0};
std::atomic<uint64_t> gSaved{0};
std::atomic<bool> gRemoveWarned{false};   // review 1 M5: one warning for the process
std::atomic<bool> gWriteWarned{false};
}  // namespace

namespace {
// One worker for the process: started with the first job, joined when the process ends.
class Worker {
public:
    ~Worker() {
        { std::lock_guard lock(mutex_); stop_ = true; }
        wake_.notify_all();
        if (thread_.joinable()) thread_.join();
    }
    void push(Job job, std::shared_ptr<PushEvidenceShared> shared);
private:
    void run();
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<std::pair<Job, std::shared_ptr<PushEvidenceShared>>> queue_;
    std::thread thread_;
    bool stop_ = false;
    // Package 19 (stream "s14-present", B3; PushEvidenceRules.h pushEvidenceChoose): the groups on disk, by quarter-hour
    // block of this session; files of earlier sessions (found at the first group) are block -1 and go first.
    std::vector<PushEvidenceKept> kept_;
    bool scanned_ = false;
    int64_t sessionStartMs_ = 0;
    uint64_t seq_ = 0, notKept_ = 0;
    void scan(const std::filesystem::path& dir, int64_t nowMs);
    void handle(Job& job, PushEvidenceShared& shared);
};
Worker& worker() { static Worker value; return value; }

void Worker::push(Job job, std::shared_ptr<PushEvidenceShared> shared) {
    std::lock_guard lock(mutex_);
    queue_.emplace_back(std::move(job), std::move(shared));
    if (!thread_.joinable()) thread_ = std::thread([this] { run(); });
    wake_.notify_one();
}

void Worker::run() {
    for (;;) {
        std::pair<Job, std::shared_ptr<PushEvidenceShared>> item;
        {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [this] { return stop_ || !queue_.empty(); });
            if (queue_.empty()) return;
            item = std::move(queue_.front());
            queue_.pop_front();
        }
        handle(item.first, *item.second);
        item.first.buffer.Reset();
        {
            std::lock_guard lock(item.second->mutex);
            if (item.second->jobs) --item.second->jobs;
            item.second->busy.store(false);
        }
        item.second->idle.notify_all();
    }
}

void Worker::scan(const std::filesystem::path& dir, int64_t nowMs) {
    scanned_ = true;
    sessionStartMs_ = nowMs;
    // Review 1 M5: only PushFPS's own file names (pushEvidenceOwnFile), oldest first; any other file is never touched.
    for (const auto& f : pushEvidenceFindOwn(dir)) {
        PushEvidenceKept k;
        k.name = f.name;
        k.block = -1;
        k.bytes = f.bytes;
        k.seq = seq_++;
        kept_.push_back(k);
    }
}

void Worker::handle(Job& job, PushEvidenceShared& shared) {
    const size_t images = job.header.images.size();
    if (!job.buffer || images < 3) return;
    void* mapped = nullptr;
    const D3D12_RANGE range{0, SIZE_T(job.imageBytes * images)};
    if (FAILED(job.buffer->Map(0, &range, &mapped)) || !mapped) return;
    // Every crop as tight rows of words.
    std::vector<std::vector<uint32_t>> crops(images * 2);
    for (size_t image = 0; image < images; ++image)
        for (size_t crop = 0; crop < 2; ++crop) {
            const auto& fp = job.footprints[crop];
            auto& out = crops[image * 2 + crop];
            out.resize(size_t(fp.Footprint.Width) * fp.Footprint.Height);
            const auto* base = static_cast<const uint8_t*>(mapped) + image * job.imageBytes + fp.Offset;
            for (uint32_t y = 0; y < fp.Footprint.Height; ++y)
                std::memcpy(out.data() + size_t(y) * fp.Footprint.Width, base + size_t(y) * fp.Footprint.RowPitch, size_t(fp.Footprint.Width) * 4);
        }
    const D3D12_RANGE none{0, 0};
    job.buffer->Unmap(0, &none);
    // Real A and real B are pictures 0 and 2 (the recorder's order).
    const double change = pushEvidenceChange(crops[0].data(), crops[4].data(), crops[0].size(), job.tenBit);
    if (change < 4.0) return;   // less than about one 8-bit code of mean change: the picture did not move, nothing is saved (next try in 2 s)
    // The side crop's own estimate (Package 19: searched +-kPushEvidenceShiftRange px): for the log line only (a crop can
    // match falsely); the file's shift is the one handed in with the group (setShift: the aim refill's checked d), else
    // unknown. The group's score (stream "s14-present", B3) takes the checked d when there is one, else this estimate.
    const auto crop = pushEvidenceShift(crops[1].data(), crops[5].data(), job.footprints[1].Footprint.Width, job.footprints[1].Footprint.Height, job.tenBit,
                                        kPushEvidenceShiftRange);
    const bool shiftKnown = job.header.dx != kPushEvidenceShiftUnknown;
    PushEvidenceShift shift = crop;
    if (shiftKnown) { shift.dx = job.header.dx; shift.dy = job.header.dy; shift.found = true; }
    std::error_code ec;
    const std::filesystem::path dir = PushEvidence::directory();
    std::filesystem::create_directories(dir, ec);
    // Package 19 (B3): scored and kept by quarter-hour block within the disk budget (PushEvidenceRules.h).
    if (!scanned_) scan(dir, job.timeMs);
    const bool mark = pushEvidenceStillMark(crops[0].data(), crops[4].data(), job.footprints[0].Footprint.Width, job.footprints[0].Footprint.Height, job.tenBit);
    const unsigned score = pushEvidenceScore(change, shift, mark);
    const int block = pushEvidenceBlock(job.timeMs, sessionStartMs_);
    job.header.group = uint32_t(seq_);
    const auto header = pushEvidenceHeaderBytes(job.header);
    uint64_t bytes = header.size();
    for (const auto& c : crops) bytes += c.size() * 4;
    gLastSavedMs.store(job.timeMs);   // a moving candidate was judged: the next one is 20 s away, kept or not
    const auto choice = pushEvidenceChoose(kept_, block, score, bytes);
    if (!choice.keep) { ++notKept_; return; }
    // Review 1 M5: a file that could not be deleted stays counted, and then nothing new is written (the bound holds).
    const bool removed = pushEvidenceApplyRemovals(kept_, choice.remove, [&](const std::string& gone) {
        std::error_code rec;
        std::filesystem::remove(dir / gone, rec);
        std::error_code xec;
        return !std::filesystem::exists(dir / gone, xec) && !xec;
    });
    if (!removed) {
        ++notKept_;
        if (!gRemoveWarned.exchange(true))
            veyra::log::warn("evidence", "an older group could not be deleted (held open or read-only); no new group is written while the "
                                         "folder would exceed 200 MB (one warning for the process)");
        return;
    }
    const std::string name = std::format("g{:05}-b{:02}-s{}.slev", seq_, block, score);
    const auto path = dir / name;
    bool ok = false;
    {
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        if (f) {
            f.write(reinterpret_cast<const char*>(header.data()), std::streamsize(header.size()));
            for (const auto& c : crops) f.write(reinterpret_cast<const char*>(c.data()), std::streamsize(c.size() * 4));
            f.flush();
            ok = f.good();
        }
    }
    if (!ok) {
        // Review 1 SHOULD 3 (d): one warning for the process, then quiet.
        if (!gWriteWarned.exchange(true))
            veyra::log::warn("evidence", std::format("group not written: evidence\\{} (folder not writable or disk full; tried again every 20 s without "
                                                     "another line; preference pushEvidence turns the crops off)", name));
        return;
    }
    shared.saved.fetch_add(1);
    gSaved.fetch_add(1);
    kept_.push_back(PushEvidenceKept{name, block, score, bytes, seq_++});
    uint64_t keptBytes = 0;
    for (const auto& k : kept_) keptBytes += k.bytes;
    std::string kinds;
    for (const auto& image : job.header.images)
        kinds += image.first == 0 ? "realA " : image.first == 1 ? "inputA " : image.first == 2 ? "realB " : image.first == 3 ? "inputB "
                                                                                                 : image.first >= 32 ? std::format("raw{} ", image.first - 32u)
                                                                                                 : std::format("generated{}@{:.3f} ", image.first - 16u, double(image.second) / 1000.0);
    // Stream "s14-present" (capture-gap evidence, item f): when the frames were copied (UTC, to the millisecond), so a capture
    // gap in the same second can be checked against it. Moments come from the session's own clock (pushEvidenceDue: tried at
    // most every 2 s, at least 20 s after the last group judged), never from a block boundary or a time of the wall clock.
    const int64_t steadyNowMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    const auto takenAt = std::chrono::floor<std::chrono::milliseconds>(std::chrono::system_clock::now() - std::chrono::milliseconds(std::max<int64_t>(0, steadyNowMs - job.timeMs)));
    veyra::log::info("evidence", std::format(
        "group={} file=evidence\\{} pictures={} [{}] multiplier={} preClean={} fastPath={} guard={} mark={} refill={} refillSeed={} refillGrown={} refillMoved={} "
        "refillFilled={} refillRestored={} refillCoreLost={} detailRestore={} centreChange={:.1f} backgroundShiftPx={} shiftSource={} cropShiftPx={} "
        "crops=centre {}x{} at {},{} + side {}x{} at {},{} format={} takenAt={:%H:%M:%S} block={} score={} stillMark={} kept={} keptMB={:.1f} removed={} notKept={} "
        "(full-resolution crops of one frame group, written by a worker thread after "
        "the pair was shown; inputA / inputB = what the generator read, rawN = generated frame N as the generator returned it, generatedN = as shown; refillCoreLost=1: the mark's core did not agree between A and B, nothing refilled or restored; detailRestore=1: rawN before Detail restore, generatedN after it; 2: Turn assist "
        "assisted the pair and rawN is taken after both; centreChange: mean change A -> B of the centre crop in 1/1023; "
        "backgroundShiftPx = the file's shift A -> B: shiftSource=aim: the aim refill's motion d (the scenery 40-72 px around the aim point, "
        "checked around the refilled region), 'unknown' (shiftSource=none) when the refill did not run or d did not pass its check; cropShiftPx: "
        "the side crop's own block match in steps of 4 px, log only (it can match falsely), 'unknown' when no shift matches clearly; "
        "takenAt = when the frames were copied (UTC; at least 20 s after the last group, on the session's own clock, never at a time of the "
        "wall clock); block = quarter hour of this session, score = 1 moving + 2 still mark at the centre + 2 fast turn (>= 96 px per real "
        "frame, from the checked d when known, else the side crop; 40-95: +1; unmatched large change: +1): at most 2 groups per block, the "
        "best, within 200 MB, earlier sessions' files removed first; nothing is uploaded; preference pushEvidence turns this off)",
        job.header.group, name, images, kinds.empty() ? kinds : kinds.substr(0, kinds.size() - 1), job.header.multiplier, (job.header.flags & 1u) ? 1 : 0,
        (job.header.flags & 2u) ? 1 : 0, (job.header.flags & 4u) ? 1 : 0, (job.header.flags & 8u) ? 1 : 0, (job.header.flags & 16u) ? 1 : 0,
        (job.header.flags & 32u) ? 1 : 0, (job.header.flags & 64u) ? 1 : 0, (job.header.flags & 128u) ? 1 : 0, (job.header.flags & 256u) ? 1 : 0,
        (job.header.flags & 512u) ? 1 : 0, (job.header.flags & 4096u) ? 1 : 0, (job.header.flags & 1024u) ? 1 : (job.header.flags & 2048u) ? 2 : 0, change,
        shiftKnown ? std::format("{},{}", job.header.dx, job.header.dy) : std::string("unknown"), pushEvidenceShiftSource(job.header.flags, job.header.dx),
        crop.found ? std::format("{},{}", crop.dx, crop.dy) : std::string("unknown"), job.header.crops[0].w, job.header.crops[0].h,
        job.header.crops[0].x, job.header.crops[0].y, job.header.crops[1].w, job.header.crops[1].h, job.header.crops[1].x, job.header.crops[1].y,
        job.header.format, takenAt, block, score, mark ? 1 : 0, kept_.size(), double(keptBytes) / 1048576.0, choice.remove.size(), notKept_));
}

}  // namespace

PushEvidence::PushEvidence() : shared_(std::make_shared<PushEvidenceShared>()) {}
// Review 1 SHOULD 3 (e): waits for the worker only while it holds THIS recorder's buffer (at most one group: one map and
// one file write of a few megabytes), on the thread that rebuilds or closes the graph.
PushEvidence::~PushEvidence() { drain(); }

std::filesystem::path PushEvidence::directory() { return runtime::logsDirectory() / "evidence"; }

bool PushEvidence::initialize(ID3D12Device* device, uint32_t width, uint32_t height, DXGI_FORMAT format, unsigned outputMode) {
    drain();
    buffer_.Reset();
    phase_ = None; awaiting_ = false; images_.clear();
    if (!device || !width || !height || (format != DXGI_FORMAT_R10G10B10A2_UNORM && format != DXGI_FORMAT_R8G8B8A8_UNORM)) return false;
    width_ = width; height_ = height; format_ = format; outputMode_ = outputMode;
    uint64_t offset = 0;
    for (unsigned crop = 0; crop < 2; ++crop) {
        rects_[crop] = pushEvidenceRect(crop, width, height);
        auto& fp = footprints_[crop];
        fp.Offset = offset;
        fp.Footprint.Format = format; fp.Footprint.Width = rects_[crop].w; fp.Footprint.Height = rects_[crop].h; fp.Footprint.Depth = 1;
        fp.Footprint.RowPitch = (rects_[crop].w * 4u + 255u) & ~255u;
        offset += (uint64_t(fp.Footprint.RowPitch) * rects_[crop].h + 511u) & ~uint64_t(511);
    }
    imageBytes_ = offset;
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = imageBytes_ * (4u + 2u * kPushEvidenceMaxGenerated); bd.Height = 1; bd.DepthOrArraySize = 1;
    bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buffer_)))) { buffer_.Reset(); return false; }
    buffer_->SetName(L"PushFPS evidence crops");
    return true;
}

PushEvidence::Phase PushEvidence::beginFrame(int64_t nowMs, bool enabled, bool generating) {
    if (!buffer_) { phase_ = None; return phase_; }
    if (phase_ == FrameA && !awaiting_) {   // the frame after A: B, when the pair is generated
        phase_ = generating && enabled ? FrameB : None;
        if (phase_ == None) images_.clear();
        generatedSeen_ = false;
        return phase_;
    }
    phase_ = None;
    const bool inFlight = awaiting_ || shared_->busy.load();
    if (!pushEvidenceDue(enabled, generating, inFlight, nowMs, lastTryMs_, gLastSavedMs.load())) return phase_;
    lastTryMs_ = nowMs ? nowMs : 1;
    ++tries_;
    images_.clear();
    phase_ = FrameA;
    return phase_;
}

void PushEvidence::record(ID3D12GraphicsCommandList* list, StateTracker& tracker, ID3D12Resource* texture, uint32_t kind, uint32_t timeMille) {
    if (!list || !texture || !buffer_ || phase_ == None) return;
    const bool forA = kind == 0 || kind == 1;
    if ((phase_ == FrameA) != forA) return;
    if (images_.size() >= 4u + 2u * kPushEvidenceMaxGenerated) return;
    for (const auto& image : images_) if (image.first == kind) return;   // once per group
    const auto desc = texture->GetDesc();
    if (desc.Width != width_ || desc.Height != height_ || desc.Format != format_) return;
    tracker.transition(list, texture, D3D12_RESOURCE_STATE_COPY_SOURCE);
    for (unsigned crop = 0; crop < 2; ++crop) {
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = buffer_.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = footprints_[crop];
        dst.PlacedFootprint.Offset += uint64_t(images_.size()) * imageBytes_;
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = texture; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        const D3D12_BOX box{rects_[crop].x, rects_[crop].y, 0, rects_[crop].x + rects_[crop].w, rects_[crop].y + rects_[crop].h, 1};
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    }
    tracker.transition(list, texture, D3D12_RESOURCE_STATE_COMMON);
    images_.emplace_back(kind, timeMille);
    if (kind >= 16 && kind < 32) generatedSeen_ = true;
}

void PushEvidence::endFrame(uint64_t fence, uint32_t multiplier, uint32_t flags) {
    if (phase_ != FrameB) return;
    phase_ = None;
    // Real A, input A, real B, input B in that order and at least one generated frame: else the group is dropped.
    if (!generatedSeen_ || images_.size() < 5 || images_[0].first != 0 || images_[1].first != 1 || images_[2].first != 2 || images_[3].first != 3) { images_.clear(); return; }
    fence_ = fence; multiplier_ = multiplier; flags_ = flags;
    shiftDx_ = shiftDy_ = kPushEvidenceShiftUnknown;
    awaiting_ = true;
}

void PushEvidence::collect(uint64_t completedFence) {
    if (!awaiting_ || fence_ > completedFence || !buffer_) return;
    awaiting_ = false;
    Job job;
    job.buffer = buffer_;
    job.footprints = footprints_;
    job.imageBytes = imageBytes_;
    job.tenBit = format_ == DXGI_FORMAT_R10G10B10A2_UNORM;
    job.timeMs = lastTryMs_;
    job.header.format = uint32_t(format_); job.header.outputMode = outputMode_; job.header.width = width_; job.header.height = height_;
    job.header.multiplier = multiplier_; job.header.flags = flags_; job.header.crops = rects_; job.header.images = images_;
    job.header.dx = shiftDx_; job.header.dy = shiftDy_;
    images_.clear();
    {
        std::lock_guard lock(shared_->mutex);
        ++shared_->jobs;
        shared_->busy.store(true);
    }
    worker().push(std::move(job), shared_);
}

uint64_t PushEvidence::saved() const { return shared_->saved.load(); }
uint64_t PushEvidence::savedInProcess() { return gSaved.load(); }
void PushEvidence::resetProcessStateForTest() { gLastSavedMs.store(0); }

void PushEvidence::drain() {
    std::unique_lock lock(shared_->mutex);
    shared_->idle.wait(lock, [this] { return shared_->jobs == 0; });
}

}  // namespace veyra::pipeline
