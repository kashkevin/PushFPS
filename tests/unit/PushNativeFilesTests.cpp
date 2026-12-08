// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// PushFPS's Native mode reads and writes PushFPS Native's own files: a settings file written by
// PushFPS Native 1.0 must read back the same, and a value PushFPS writes must change that line only.
#include "veyra/ui/PushNativeFiles.h"

#include <cstdio>
#include <string>

static int failures = 0;
static void check(bool ok, const std::string& label) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", label.c_str());
    if (!ok) ++failures;
}

int main() {
    using namespace veyra::ui::native;
    // A file exactly as PushFPS Native 1.0's settings_file::write makes it.
    const std::string native =
        "; PushFPS Native settings for one game\nEnabled=1\nFrameGeneration=3\nPacing=1\nHoldStillPixels=0\nNativeHDR=1\n"
        "PaperWhite=240\nPeakBrightness=1400\nHighlights=0.65\nHDRSaturation=1.10\nGameGamma=0\nSharpen=0.35\nBrightness=1.00\n"
        "Contrast=1.00\nSaturation=1.20\nFPSLimit=72\nPerformanceOverlay=1\nPerformanceCorner=2\nStartupNotice=0\nMenuScale=1.25\n"
        "MenuKey=78\nMenuCtrl=1\nMenuShift=1\nMenuAlt=0\n";
    check(value(native, "FrameGeneration") == 3 && value(native, "Pacing") == 1 && value(native, "HoldStillPixels") == 0, "whole numbers and flags read");
    check(value(native, "PaperWhite") == 240 && value(native, "PeakBrightness") == 1400 && std::fabs(value(native, "Highlights") - 0.65) < 1e-9, "real numbers read");
    check(value(native, "FPSLimit") == 72 && value(native, "StartupNotice") == 0 && value(native, "PerformanceOverlay") == 1, "the rest read");
    // Defaults when the file or a line is missing.
    check(value("", "FrameGeneration") == 1 && value("", "Enabled") == 1 && value("", "PaperWhite") == 200 && value("", "PeakBrightness") == 0 &&
          value("", "StartupNotice") == 1 && value("", "HoldStillPixels") == 1, "defaults are PushFPS Native's");
    // Ranges, as PushFPS Native's clamp().
    check(value("FrameGeneration=9\n", "FrameGeneration") == 4 && value("FrameGeneration=-2\n", "FrameGeneration") == 1, "frame generation 1..4");
    check(value("PeakBrightness=50\n", "PeakBrightness") == 200 && value("PeakBrightness=0\n", "PeakBrightness") == 0 && value("PeakBrightness=-5\n", "PeakBrightness") == 0,
          "peak brightness: 0 is the screen's own, otherwise 200..10000");
    check(value("FPSLimit=5\n", "FPSLimit") == 20 && value("FPSLimit=0\n", "FPSLimit") == 0 && value("FPSLimit=9999\n", "FPSLimit") == 500, "frame rate limit: 0 off, otherwise 20..500");
    check(value("PaperWhite=abc\n", "PaperWhite") == 200 && value("PaperWhite=nan\n", "PaperWhite") == 200 && value("Enabled=maybe\n", "Enabled") == 1,
          "a value that is not a number keeps the default");
    check(value("FrameGeneration=2\nFrameGeneration=4\n", "FrameGeneration") == 4, "the last line wins, as in PushFPS Native");
    check(value(native, "Unknown") == 0 && find("MenuKey") == nullptr, "unknown keys are not PushFPS's to read");

    // Writing one value changes that line only.
    const std::string w = withValue(native, "FrameGeneration", 2);
    check(value(w, "FrameGeneration") == 2, "a written value reads back");
    check(w.find("MenuKey=78\n") != std::string::npos && w.find("HDRSaturation=1.10\n") != std::string::npos && w.find("MenuScale=1.25\n") != std::string::npos,
          "keys PushFPS does not know are kept");
    check(w.size() == native.size(), "nothing else changed (same length after 3 -> 2)");
    check(value(withValue(native, "PaperWhite", 9999), "PaperWhite") == 500, "a written value is brought into range");
    const std::string fresh = withValue("", "NativeHDR", 1);
    check(value(fresh, "NativeHDR") == 1 && fresh[0] == ';', "a new file gets a comment line and the value");
    const std::string twice = withValue("FrameGeneration=2\nFrameGeneration=4\n", "FrameGeneration", 3);
    check(twice == "FrameGeneration=3\n", "a key written twice is left once");
    check(value(withValue("Sharpen=0.1", "Sharpen", 0.5), "Sharpen") == 0.5 && withValue("Sharpen=0.1", "Sharpen", 0.5) == "Sharpen=0.50\n", "a last line without a line end");
    check(withValue(native, "MenuKey", 1) == native, "an unknown key changes nothing");
    check(withValue("x=1\r\nFrameGeneration=2\r\n", "FrameGeneration", 4).find("x=1\r\n") == 0, "Windows line ends are kept on other lines");

    // app.ini, shared with PushFPS Native's own app.
    AppList a;
    a.accepted = true;
    a.games = {"C:\\Games\\A\\a.exe", "D:\\SteamLibrary\\steamapps\\common\\B\\b.exe"};
    const AppList r = parseApp(writeApp(a));
    check(r.accepted && r.games == a.games, "app.ini written and read back");
    check(writeApp(a).rfind("; PushFPS Native app: the games you added.\nAcceptedSafetyNotice=1\nGame=", 0) == 0, "the same layout as PushFPS Native's app");
    check(parseApp("Game=x\r\nGame=x\nGame=\nAcceptedSafetyNotice=0\n").games.size() == 1 && !parseApp("AcceptedSafetyNotice=0\n").accepted,
          "doubles, empty entries and a refused notice");
    AppList bad;
    bad.games = {"C:\\a.exe\nGame=C:\\evil.exe"};
    check(parseApp(writeApp(bad)).games.empty(), "a path with a line break is never written");
    check(safeName(L"game.exe") == L"game.exe" && safeName(L"a:b?.exe") == L"a_b_.exe" && safeName(L"..") == L"game", "file names as PushFPS Native makes them");

    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
