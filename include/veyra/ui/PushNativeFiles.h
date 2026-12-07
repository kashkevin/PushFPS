// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
//
// PushFPS's Native mode: the files PushFPS Native keeps in %LOCALAPPDATA%\PushFPS Native, read and
// written the way PushFPS Native itself does, so its own app and PushFPS's Native mode share one list
// of games and one set of settings per game.
//   app.ini           "AcceptedSafetyNotice=1" and one "Game=<path>" per game (PushFPS Native's
//                     launcher/Main.cpp loadData / saveData)
//   games\<exe>.ini   Key=Value lines (its src/core/Settings.h); <exe> made safe as its Paths.cpp does
// The keys, defaults and ranges below are PushFPS Native 1.0's: change them together with that file.
// A value out of range is brought into range here as PushFPS Native would; keys PushFPS does not know
// are kept as they are when a value is written.
//
// Pure: no Qt, no Windows (tests/unit/PushNativeFilesTests.cpp, also g++).
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace veyra::ui::native {

enum class Kind { Flag, Whole, Real };

struct Key {
    const char* name;
    Kind kind;
    double fallback;
    double low;
    double high;
    bool zeroIsOff;   // 0 means "off" / "the screen's own" and is kept below `low`
};

// The settings PushFPS's Native mode shows (the in-game menu has these and a few more).
inline const std::vector<Key>& keys() {
    static const std::vector<Key> k = {
        {"Enabled", Kind::Flag, 1, 0, 1, false},
        {"FrameGeneration", Kind::Whole, 1, 1, 4, false},
        {"Pacing", Kind::Whole, 0, 0, 1, false},
        {"HoldStillPixels", Kind::Flag, 1, 0, 1, false},
        {"NativeHDR", Kind::Flag, 0, 0, 1, false},
        {"PaperWhite", Kind::Real, 200, 80, 500, false},
        {"PeakBrightness", Kind::Real, 0, 200, 10000, true},
        {"Highlights", Kind::Real, 0.5, 0, 1, false},
        {"Sharpen", Kind::Real, 0, 0, 1, false},
        {"Saturation", Kind::Real, 1, 0, 2, false},
        {"FPSLimit", Kind::Whole, 0, 20, 500, true},
        {"PerformanceOverlay", Kind::Flag, 0, 0, 1, false},
        {"StartupNotice", Kind::Flag, 1, 0, 1, false},
    };
    return k;
}

inline const Key* find(const std::string& name) {
    for (const Key& k : keys())
        if (name == k.name) return &k;
    return nullptr;
}

inline std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r')) --b;
    return s.substr(a, b - a);
}

inline double clampTo(const Key& k, double v) {
    if (!std::isfinite(v)) return k.fallback;
    if (k.zeroIsOff && v <= 0) return 0;
    v = std::clamp(v, k.low, k.high);
    if (k.kind != Kind::Real) v = std::round(v);
    return v;
}

// The value of `name` in a settings file: its default when the line is missing or not a number.
inline double value(const std::string& text, const std::string& name) {
    const Key* k = find(name);
    if (!k) return 0;
    double v = k->fallback;
    size_t pos = 0;
    int lines = 0;
    while (pos < text.size() && lines++ < 4096) {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        const std::string line = trim(text.substr(pos, end - pos));
        pos = end + 1;
        if (line.empty() || line[0] == ';' || line[0] == '#' || line[0] == '[') continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos || trim(line.substr(0, eq)) != name) continue;
        const std::string s = trim(line.substr(eq + 1));
        if (k->kind == Kind::Flag) {
            if (s == "1" || s == "true" || s == "on" || s == "yes") v = 1;
            else if (s == "0" || s == "false" || s == "off" || s == "no") v = 0;
            continue;
        }
        if (s.empty() || s.size() > 32) continue;
        char* stop = nullptr;
        const double d = std::strtod(s.c_str(), &stop);
        if (stop != s.c_str() && *stop == '\0') v = d;
    }
    return clampTo(*k, v);
}

inline std::string format(const Key& k, double v) {
    char b[32];
    if (k.kind == Kind::Real) std::snprintf(b, sizeof b, k.name == std::string("PaperWhite") || k.name == std::string("PeakBrightness") ? "%.0f" : "%.2f", v);
    else std::snprintf(b, sizeof b, "%d", int(v));
    return b;
}

// The settings file with `name` set to `v` (brought into range): the line is replaced where it is,
// or added at the end; every other line stays. An unknown key changes nothing.
inline std::string withValue(const std::string& text, const std::string& name, double v) {
    const Key* k = find(name);
    if (!k) return text;
    const std::string line = std::string(k->name) + "=" + format(*k, clampTo(*k, v));
    std::string out;
    bool done = false;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        const std::string raw = text.substr(pos, end - pos);
        pos = end + 1;
        const std::string t = trim(raw);
        const size_t eq = t.find('=');
        const bool same = !t.empty() && t[0] != ';' && t[0] != '#' && eq != std::string::npos && trim(t.substr(0, eq)) == name;
        if (same) {
            if (!done) { out += line + "\n"; done = true; }
            continue;   // a second line for the same key would win in PushFPS Native's reader: dropped
        }
        out += raw;
        if (end < text.size() || !raw.empty()) out += "\n";
    }
    if (text.empty()) out = "; PushFPS Native settings for one game (written by PushFPS's Native mode).\n";
    if (!done) {
        if (!out.empty() && out.back() != '\n') out += "\n";
        out += line + "\n";
    }
    return out;
}

// %LOCALAPPDATA%\PushFPS Native\games\<this>.ini for a game's program name (Paths.cpp safeName).
inline std::wstring safeName(std::wstring n) {
    for (wchar_t& c : n)
        if (c < 32 || c == L'\\' || c == L'/' || c == L':' || c == L'*' || c == L'?' || c == L'"' || c == L'<' || c == L'>' || c == L'|') c = L'_';
    if (n.empty() || n == L"." || n == L"..") n = L"game";
    return n;
}

// ---- app.ini: the list of games and whether the safety notice was read ----

struct AppList {
    bool accepted = false;
    std::vector<std::string> games;   // UTF-8 paths, in the order they were added
};

inline AppList parseApp(const std::string& text) {
    AppList a;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(pos, end - pos);
        pos = end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line == "AcceptedSafetyNotice=1") a.accepted = true;
        else if (line.rfind("Game=", 0) == 0 && line.size() > 5 && a.games.size() < 500) {
            const std::string g = line.substr(5);
            if (std::find(a.games.begin(), a.games.end(), g) == a.games.end()) a.games.push_back(g);
        }
    }
    return a;
}

inline std::string writeApp(const AppList& a) {
    std::string text = "; PushFPS Native app: the games you added.\n";
    if (a.accepted) text += "AcceptedSafetyNotice=1\n";
    for (const std::string& g : a.games) {
        if (g.find('\n') != std::string::npos || g.find('\r') != std::string::npos) continue;
        text += "Game=" + g + "\n";
    }
    return text;
}

}  // namespace veyra::ui::native
