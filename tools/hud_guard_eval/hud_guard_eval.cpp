// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// OFFLINE (CPU): HUD Guard (pipeline/PushHudGuard.h) on synthetic scenes (tests/remoteplay/HudGuardScene.h) at 2X, 3X
// and 4X, for the raw generator, compose only and pre-clean + compose. Two generators: SIMULATED (every pixel moves with
// the camera, the mechanism of the crosshair copies; not VFG, not PushWarp) and PERFECT (the truth: any wrong pixel then
// comes from the guard itself). Columns per mode:
//   ghost  pixels farther than 3 px from the overlay that differ > 8 codes from the generator's overlay-free output
//   ovl%   overlay pixels within half a code of the truth
//   wrong  pixels anywhere / farther than 3 px from the overlay > 8 codes from the truth (background damage)
//   d1/d2/d3  mean error (codes) at 1, 2, 3 px from the overlay; ring  mean error 4-12 px
// Per generated frame, 8 measured pairs (16 for the change scene). Build and run from the repository root:
//   g++ -std=c++20 -O2 -Iinclude -Itests/remoteplay tools/hud_guard_eval/hud_guard_eval.cpp -o hud_guard_eval && ./hud_guard_eval
// Frames for the quality bench (exp/s12-bench) and downscale studies:
//   ./hud_guard_eval --write <dir> [--size 384x216]
// writes, for the crosshair (2 px, circle 24, SDR and HDR10), text and minimap scenes at 2X and 3X, the raw generator's
// and HUD Guard's displayed frames in order (real B of each pair after its generated frames), the truth at each generated
// frame's time and the generator's overlay-free output, as 16-bit PGM (frames.h) with a manifest.json per run:
//   <dir>/<scene>/<raw|guard>-<m>x/<kind>-k<pair>-s<sub>.pgm
#include "frames.h"
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

using namespace hud_guard_scene;
using namespace hud_guard_frames;

namespace {
int writeFrames(const std::string& dir, unsigned w, unsigned h) {
    struct Case { const char* slug; Overlay o; Camera c; bool hdr; };
    const Case cases[] = {
        {"crosshair2-circle24", {Overlay::Kind::Crosshair, 2, 14, 1.0f}, {true, 24}, false},
        {"crosshair2-circle24-hdr10", {Overlay::Kind::Crosshair, 2, 14, 1.0f}, {true, 24}, true},
        {"crosshair1-circle24", {Overlay::Kind::Crosshair, 1, 14, 1.0f}, {true, 24}, false},
        {"text2-pan24", {Overlay::Kind::Text, 2, 14, 1.0f}, {false, 24}, false},
        {"minimap3-pan24", {Overlay::Kind::Minimap, 2, 14, 1.0f}, {false, 24}, false},
    };
    unsigned files = 0;
    for (const auto& c : cases) {
        const Scene s(w, h, c.o, c.c, {}, {}, c.hdr);
        for (unsigned m : {2u, 3u})
            for (Mode mode : {Mode::Raw, Mode::CleanAndCompose}) {
                const std::string folder = dir + "/" + c.slug + "/" + (mode == Mode::Raw ? "raw-" : "guard-") + std::to_string(m) + "x";
                std::filesystem::create_directories(folder);
                std::string manifest = "{\n \"scene\": \"" + std::string(c.slug) + "\", \"width\": " + std::to_string(w) + ", \"height\": " +
                                       std::to_string(h) + ", \"multiplier\": " + std::to_string(m) + ", \"mode\": \"" + (mode == Mode::Raw ? "raw" : "guard") +
                                       "\", \"values\": \"" + (c.hdr ? "PQ code" : "sRGB code") + " x 65535\", \"generator\": \"SIMULATED block motion (not VFG)\",\n \"frames\": [\n";
                bool first = true;
                run(s, m, mode, 16, 8, Generator::Simulated, [&](int k, unsigned sub, float t, const char* kind, const std::vector<std::uint32_t>& words) {
                    const std::string name = std::string(kind) + "-k" + std::to_string(k) + "-s" + std::to_string(sub) + ".pgm";
                    if (writePgm16(folder + "/" + name, w, h, codes(s, words))) ++files;
                    char line[256];
                    std::snprintf(line, sizeof line, "%s  {\"file\": \"%s\", \"pair\": %d, \"sub\": %u, \"t\": %.6f, \"kind\": \"%s\"}", first ? "" : ",\n",
                                  name.c_str(), k, sub, double(t), kind);
                    manifest += line;
                    first = false;
                });
                manifest += "\n ]\n}\n";
                std::FILE* f = std::fopen((folder + "/manifest.json").c_str(), "wb");
                if (f) { std::fwrite(manifest.data(), 1, manifest.size(), f); std::fclose(f); }
            }
    }
    std::printf("wrote %u frames under %s\n", files, dir.c_str());
    return files ? 0 : 1;
}
}  // namespace

int main(int argc, char** argv) {
    std::string writeDir;
    unsigned ww = 384, wh = 216;
    for (int i = 1; i + 1 < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--write") writeDir = argv[i + 1];
        else if (a == "--size") { unsigned x = 0, y = 0; if (std::sscanf(argv[i + 1], "%ux%u", &x, &y) == 2 && x >= 64 && y >= 64) { ww = x; wh = y; } }
    }
    if (!writeDir.empty()) return writeFrames(writeDir, ww, wh);
    if (argc > 1 && std::string(argv[1]) == "--sweep") {
        // Review 3 MUST 1: a still textured scene with independent noise (film grain / capture noise), 40 frames: share
        // of the picture protected in the last frame (0 expected; before the box-mean surround count: 60 % SDR sigma 0.01,
        // 50 % HDR10 sigma 0.008).
        std::printf("still scene + noise, 256x160, 40 frames: protected share of the last frame (SIMULATED)\n");
        for (bool hdr : {false, true})
            for (float sigma : {0.003f, 0.006f, 0.008f, 0.01f, 0.015f}) {
                veyra::pipeline::PushHudGuardReference g(256, 160);
                auto prev = noisyStill(256, 160, 0, sigma, hdr);
                g.update(prev, prev, hdr, true);
                std::uint64_t last = 0;
                for (int k = 1; k <= 40; ++k) { const auto b = noisyStill(256, 160, k, sigma, hdr); last = g.update(prev, b, hdr, false).protect; prev = b; }
                std::printf("  %s sigma %.3f: %.1f %%\n", hdr ? "HDR10" : "SDR  ", double(sigma), 100.0 * double(last) / (256.0 * 160.0));
            }
        // Review 2 (2a): does protection start? 2-px crosshair over low-contrast texture of a given range, panned at a given
        // speed (circle), 3X; per cell: share of the measured pairs with the crosshair protected, and ghost px raw -> guard.
        std::printf("texture range x pan speed (px/frame): protected pairs %% / ghost px raw -> guard (3X, SIMULATED)\n%-8s", "range");
        const float speeds[] = {4, 8, 16, 24, 48};
        for (float sp : speeds) std::printf(" | %14.0f", double(sp));
        std::printf("\n");
        for (float range : {0.02f, 0.04f, 0.06f, 0.08f, 0.10f, 0.15f, 0.20f, 0.30f}) {
            std::printf("%-8.2f", double(range));
            for (float sp : speeds) {
                const Scene sc(160, 112, {Overlay::Kind::Crosshair, 2, 14, 1.0f}, {true, sp}, {World::Kind::LowContrast, range});
                veyra::pipeline::PushHudGuardReference g(160, 112);
                auto prev = sc.frame(0, true);
                g.update(prev, prev, false, true);
                int armed = 0;
                for (int k = 1; k < 16; ++k) { const auto b = sc.frame(k, true); if (g.update(prev, b, false, false).aimProtect > 0 && k >= 8) ++armed; prev = b; }
                const auto raw = run(sc, 3, Mode::Raw, 16, 8), both = run(sc, 3, Mode::CleanAndCompose, 16, 8);
                std::printf(" | %3.0f%% %4llu->%-4llu", 100.0 * armed / 8.0, (unsigned long long)raw.mean.ghostPixels, (unsigned long long)both.mean.ghostPixels);
            }
            std::printf("\n");
        }
        return 0;
    }
    if (argc > 1 && std::string(argv[1]) == "--tiles") {
        // Stream "s13-hud" review 1 MUST 2 (b): how many 16 x 16 tiles the pre-clean and the compose visit per protected
        // pixel, for still HUD structures made of thin strokes over a panning picture (CPU reference, no generator). It
        // shows why the pre-clean's budget (kPushHudGuardCleanBudget) counts cleaned pixels and not tiles: the ratio
        // depends on the shape (and single stray pixels fill a tile each).
        using hud_guard_scene::HudShape;
        struct T { const char* name; HudShape shape; int x0, y0, x1, y1; };
        const std::uint32_t W = 640, H = 360;
        const T cases[] = {
            {"vertical 2-px strokes every 8 px", HudShape::Bars, 40, 40, 360, 200},
            {"text, 2-px strokes (12 x 16 glyphs)", HudShape::Text, 40, 40, 360, 200},
            {"3-px rings r 30 (minimap, dials)", HudShape::Rings, 40, 40, 360, 200},
            {"2-px outline of a 320 x 160 panel", HudShape::Frame, 40, 40, 360, 200},
            {"2-px outline of a 320 x 12 bar", HudShape::Frame, 40, 40, 360, 52},
            {"one 2-px line, 320 px", HudShape::Frame, 40, 40, 360, 42},
        };
        std::printf("%-40s %9s %9s %9s %9s %11s %11s %11s\n", "shape (SIMULATED picture, CPU reference)", "paintedPx", "protectPx", "cleanPx", "guardTile",
                    "cleanTiles", "protPx/tile", "tiles/100k");
        for (const auto& c : cases) {
            const Scene s(W, H, {Overlay::Kind::None}, {false, 24});
            veyra::pipeline::PushHudGuardReference guard(W, H);
            guard.setBudget(1u << 30, veyra::pipeline::kPushHudGuardCentreTiles);
            std::vector<std::uint32_t> prev;
            std::uint64_t painted = 0;
            veyra::pipeline::PushHudGuardCounts counts{};
            for (int k = 0; k < 24; ++k) {
                auto b = s.frame(k, false);
                painted = hud_guard_scene::paintHud(b, W, H, c.shape, c.x0, c.y0, c.x1, c.y1, false);
                counts = guard.update(k ? prev : b, b, false, k == 0);
                prev = b;
            }
            const double perTile = guard.cleanTilesAll() ? double(counts.protect) / double(guard.cleanTilesAll()) : 0.0;
            std::printf("%-40s %9llu %9u %9u %9u %11u %11.1f %11.0f\n", c.name, (unsigned long long)painted, unsigned(counts.protect), unsigned(counts.clean), guard.guardTiles(),
                        guard.cleanTilesAll(), perTile, perTile > 0 ? 100000.0 / perTile : 0.0);
        }
        std::printf("tiles/100k: pre-clean tiles per 100 000 protected pixels. The owner's session (Package 17 log, 1 673 lines): protectPx p50 43.9k, "
                    "p90 164k, max 517k; cleanPx p50 33.8k, p90 138k, max 417k.\n");
        return 0;
    }
    if (argc > 1 && std::string(argv[1]) == "--s13") {
        // Stream "s13-hud": Package 17's guard (mask of the pair's own B) against the fast path (plan learned up to A, every
        // pixel checked in the pair) without and with the mark rule, 3X. SIMULATED generator unless the name says PERFECT.
        struct S13 { const char* name; Overlay o; Camera c; World w; Mover m; bool hdr; Generator g; };
        const Overlay opaque{Overlay::Kind::Crosshair, 2, 14, 1.0f};
        Overlay rim2 = opaque; rim2.rim = 2;
        Overlay rim3 = opaque; rim3.rim = 3;
        Overlay outline = opaque; outline.rim = 2; outline.rimValue = 0.05f;
        Overlay soft9 = opaque; soft9.alpha = 0.9f; soft9.rim = 2;
        Overlay soft8 = opaque; soft8.alpha = 0.8f; soft8.rim = 2;
        const S13 cases[] = {
            {"opaque 2px, circle 24", opaque, {true, 24}, {}, {}, false, Generator::Simulated},
            {"opaque 2px, circle 24, HDR10", opaque, {true, 24}, {}, {}, true, Generator::Simulated},
            {"opaque 2px, circle 48", opaque, {true, 48}, {}, {}, false, Generator::Simulated},
            {"AA fringe 0.5, circle 24", {Overlay::Kind::Crosshair, 2, 14, 1.0f, 0.96f, -1, 0.55f, 0.5f}, {true, 24}, {}, {}, false, Generator::Simulated},
            {"soft rim 2 px, circle 24", rim2, {true, 24}, {}, {}, false, Generator::Simulated},
            {"soft rim 2 px, circle 24, HDR10", rim2, {true, 24}, {}, {}, true, Generator::Simulated},
            {"soft rim 3 px, circle 24", rim3, {true, 24}, {}, {}, false, Generator::Simulated},
            {"soft rim 3 px, circle 48", rim3, {true, 48}, {}, {}, false, Generator::Simulated},
            {"dark outline 2 px, circle 24", outline, {true, 24}, {}, {}, false, Generator::Simulated},
            {"alpha 0.9 + rim 2, circle 24", soft9, {true, 24}, {}, {}, false, Generator::Simulated},
            {"alpha 0.8 + rim 2, circle 24", soft8, {true, 24}, {}, {}, false, Generator::Simulated},
            {"alpha 0.6, circle 24", {Overlay::Kind::Crosshair, 2, 14, 0.6f}, {true, 24}, {}, {}, false, Generator::Simulated},
            {"text 2px, pan 24", {Overlay::Kind::Text, 2, 14, 1.0f}, {false, 24}, {}, {}, false, Generator::Simulated},
            {"minimap ring, pan 24", {Overlay::Kind::Minimap, 2, 14, 1.0f}, {false, 24}, {}, {}, false, Generator::Simulated},
            {"PERFECT soft rim 3 px, circle 24", rim3, {true, 24}, {}, {}, false, Generator::Perfect},
            {"PERFECT opaque, circle 24", opaque, {true, 24}, {}, {}, false, Generator::Perfect},
            {"PERFECT sky + trunks + crosshair, pan 24", opaque, {false, 24}, {World::Kind::SkyTrunks}, {}, false, Generator::Perfect},
            {"PERFECT dark bar behind crosshair, pan 24", opaque, {false, 24}, {}, {true, 30, 4, 60, 0.08f}, false, Generator::Perfect},
            {"PERFECT dark bar behind rim-3 crosshair", rim3, {false, 24}, {}, {true, 30, 4, 60, 0.08f}, false, Generator::Perfect},
            {"PERFECT no overlay, textured circle 24", {Overlay::Kind::None}, {true, 24}, {}, {}, false, Generator::Perfect},
            {"PERFECT no overlay, sky + trunks pan 24", {Overlay::Kind::None}, {false, 24}, {World::Kind::SkyTrunks}, {}, false, Generator::Perfect},
            {"PERFECT thin bar 12 px/f, still camera", {Overlay::Kind::None}, {false, 0}, {}, {true, 12}, false, Generator::Perfect},
        };
        veyra::pipeline::PushHudGuardParams markRules;
        markRules.mark = true;
        // Sweeps: --s13 [name filter] [strong share reach]
        const std::string only = argc > 2 ? argv[2] : "";
        if (argc > 5) { markRules.markStrong = float(std::atof(argv[3])); markRules.markShare = float(std::atof(argv[4])); markRules.markSoft = unsigned(std::atoi(argv[5])); }
        std::printf("%-44s | %-26s | %-26s | %-26s | %-26s\n", "scene (3X; ghost ovl%% wrong/far ring)", "raw", "Package 17", "fast path", "fast path + mark");
        for (const auto& c : cases) {
            if (!only.empty() && std::string(c.name).find(only) == std::string::npos) continue;
            const Scene s(256, 160, c.o, c.c, c.w, c.m, c.hdr);
            const auto r = run(s, 3, Mode::Raw, 20, 8, c.g), p17 = run(s, 3, Mode::CleanAndCompose, 20, 8, c.g), fast = run(s, 3, Mode::Prior, 20, 8, c.g),
                       mark = run(s, 3, Mode::Prior, 20, 8, c.g, {}, markRules);
            auto cell = [](const Result& x) {
                static char b[4][96]; static int i = 0; i = (i + 1) & 3;
                std::snprintf(b[i], 96, "%4llu %3.0f%% %4llu/%4llu %4.1f", (unsigned long long)x.mean.ghostPixels,
                              x.mean.overlayPixels ? 100.0 * double(x.mean.overlayExact) / double(x.mean.overlayPixels) : 100.0,
                              (unsigned long long)x.mean.wrongPixels, (unsigned long long)x.mean.wrongFar, x.mean.ringMean);
                return b[i];
            };
            std::printf("%-44s | %-26s | %-26s | %-26s | %-26s\n", c.name, cell(r), cell(p17), cell(fast), cell(mark));
        }
        return 0;
    }
    const bool quick = argc > 1 && std::string(argv[1]) == "--quick";
    struct Case { const char* name; Overlay o; Camera c; World w; Mover m; bool hdr; Generator g; int frames, from; bool all; };
    const Overlay cross2{Overlay::Kind::Crosshair, 2, 14, 1.0f};
    const Overlay none{Overlay::Kind::None};
    const Case cases[] = {
        {"crosshair 1px opaque, pan 24", {Overlay::Kind::Crosshair, 1, 14, 1.0f}, {false, 24}, {}, {}, false, Generator::Simulated, 16, 8, false},
        {"crosshair 2px opaque, pan 24", cross2, {false, 24}, {}, {}, false, Generator::Simulated, 16, 8, false},
        {"crosshair 3px opaque, pan 24", {Overlay::Kind::Crosshair, 3, 14, 1.0f}, {false, 24}, {}, {}, false, Generator::Simulated, 16, 8, false},
        {"crosshair 2px, pan 8", cross2, {false, 8}, {}, {}, false, Generator::Simulated, 16, 8, false},
        {"crosshair 2px, pan 48", cross2, {false, 48}, {}, {}, false, Generator::Simulated, 16, 8, false},
        {"crosshair 2px, diagonal 24", cross2, {false, 24, 6, 0.7071f, 0.7071f}, {}, {}, false, Generator::Simulated, 16, 8, false},
        {"crosshair 2px, circle 24", cross2, {true, 24}, {}, {}, false, Generator::Simulated, 16, 8, true},
        {"crosshair 2px, circle 24, HDR10", cross2, {true, 24}, {}, {}, true, Generator::Simulated, 16, 8, true},
        {"crosshair 2px, circle 24, aims (changes) at 10", {Overlay::Kind::Crosshair, 2, 14, 1.0f, 0.96f, 10, 0.55f}, {true, 24}, {}, {}, false, Generator::Simulated, 18, 10, true},
        {"crosshair 2px + AA fringe 0.5, circle 24", {Overlay::Kind::Crosshair, 2, 14, 1.0f, 0.96f, -1, 0.55f, 0.5f}, {true, 24}, {}, {}, false, Generator::Simulated, 16, 8, true},
        {"crosshair 2px + AA fringe 0.3, circle 24", {Overlay::Kind::Crosshair, 2, 14, 1.0f, 0.96f, -1, 0.55f, 0.3f}, {true, 24}, {}, {}, false, Generator::Simulated, 16, 8, true},
        {"crosshair alpha 0.9, circle 24", {Overlay::Kind::Crosshair, 2, 14, 0.9f}, {true, 24}, {}, {}, false, Generator::Simulated, 16, 8, false},
        {"crosshair alpha 0.6, circle 24", {Overlay::Kind::Crosshair, 2, 14, 0.6f}, {true, 24}, {}, {}, false, Generator::Simulated, 16, 8, false},
        {"text strokes 2px, pan 24", {Overlay::Kind::Text, 2, 14, 1.0f}, {false, 24}, {}, {}, false, Generator::Simulated, 16, 8, true},
        {"minimap ring 3px + moving map, pan 24", {Overlay::Kind::Minimap, 2, 14, 1.0f}, {false, 24}, {}, {}, false, Generator::Simulated, 16, 8, true},
        // Damage scenes (review MUST 1), PERFECT generator: raw is the truth.
        {"DAMAGE thin bar 12 px/f, still camera, textured", none, {false, 0}, {}, {true, 12}, false, Generator::Perfect, 16, 8, true},
        {"DAMAGE thin bar 20 px/f, still camera, textured", none, {false, 0}, {}, {true, 20}, false, Generator::Perfect, 16, 8, true},
        {"DAMAGE thin bar 12 px/f, still camera, crosshair", cross2, {false, 0}, {}, {true, 12}, false, Generator::Perfect, 16, 8, true},
        {"DAMAGE thin bar 12 px/f, still, low contrast", none, {false, 0}, {World::Kind::LowContrast, 0.05f}, {true, 12}, false, Generator::Perfect, 16, 8, true},
        {"DAMAGE sky + trunks, pan 24", none, {false, 24}, {World::Kind::SkyTrunks}, {}, false, Generator::Perfect, 16, 8, true},
        {"DAMAGE sky + trunks, pan 24, crosshair", cross2, {false, 24}, {World::Kind::SkyTrunks}, {}, false, Generator::Perfect, 16, 8, true},
        {"DAMAGE dark bar behind crosshair, pan 24", cross2, {false, 24}, {}, {true, 30, 4, 60, 0.08f}, false, Generator::Perfect, 16, 8, true},
        {"DAMAGE dark bar behind AA crosshair, pan 24", {Overlay::Kind::Crosshair, 2, 14, 1.0f, 0.96f, -1, 0.55f, 0.5f}, {false, 24}, {}, {true, 30, 4, 60, 0.08f}, false, Generator::Perfect, 16, 8, true},
        {"DAMAGE low-contrast 0.05 pan 24", none, {false, 24}, {World::Kind::LowContrast, 0.05f}, {}, false, Generator::Perfect, 16, 8, true},
        {"DAMAGE low-contrast 0.05 pan 24, HDR10", none, {false, 24}, {World::Kind::LowContrast, 0.05f}, {}, true, Generator::Perfect, 16, 8, true},
        {"DAMAGE low-contrast 0.05 pan 24 (simulated gen)", none, {false, 24}, {World::Kind::LowContrast, 0.05f}, {}, false, Generator::Simulated, 16, 8, true},
        {"DAMAGE sky + trunks, pan 24 (simulated gen)", none, {false, 24}, {World::Kind::SkyTrunks}, {}, false, Generator::Simulated, 16, 8, true},
    };
    std::printf("%-48s %2s | %-48s | %-48s | %-48s\n", "scene", "x", "raw: ghost ovl% wrong/far d1/d2/d3 ring", "compose only", "pre-clean + compose");
    for (const auto& c : cases) {
        if (quick && !c.all) continue;
        const Scene s(256, 160, c.o, c.c, c.w, c.m, c.hdr);
        for (unsigned m : {2u, 3u, 4u}) {
            if (quick && m == 4) continue;
            const auto r = run(s, m, Mode::Raw, c.frames, c.from, c.g), o1 = run(s, m, Mode::ComposeOnly, c.frames, c.from, c.g),
                       o2 = run(s, m, Mode::CleanAndCompose, c.frames, c.from, c.g);
            auto cell = [](const Result& x) {
                static char b[4][112]; static int i = 0; i = (i + 1) & 3;
                std::snprintf(b[i], 112, "%4llu %3.0f%% %5llu/%5llu %4.1f/%4.1f/%4.1f %4.1f", (unsigned long long)x.mean.ghostPixels,
                              x.mean.overlayPixels ? 100.0 * double(x.mean.overlayExact) / double(x.mean.overlayPixels) : 100.0,
                              (unsigned long long)x.mean.wrongPixels, (unsigned long long)x.mean.wrongFar, x.mean.near1, x.mean.near2, x.mean.near3, x.mean.ringMean);
                return b[i];
            };
            std::printf("%-48s %uX | %s | %s | %s\n", c.name, m, cell(r), cell(o1), cell(o2));
        }
    }
    return 0;
}
