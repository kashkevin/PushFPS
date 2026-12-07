// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
//
// PushFPS's Native mode (4.7): PushFPS Native, the PC-game member of the family
// (https://github.com/DosukaSOL/PushFPS-Native), set up from inside PushFPS.
//
// PushFPS Native is an optional package in <PushFPS folder>\native, installed by the installer when the
// user says yes, or later from Settings (both run Install-PushFPS.ps1, which downloads the release pinned
// when this PushFPS was built and checks its SHA-256). The page "native" exists only while it is there.
//
// Everything that touches a game goes through PushFPS Native's own app ("PushFPS Native.exe"):
//   --check <game.exe> --json      what it finds (anti-cheat, Steam's record, another mod, ...)
//   --install <game.exe> [--keep-other] [--offline]
//   --remove <game.exe>
// so its safety rules (anti-cheat, Steam's VAC and multiplayer-only games, 32-bit programs beside the game)
// are the same here as in its own app. A game folder that needs administrator rights is asked for through
// Windows' prompt, for that one command. The list of games and each game's settings are PushFPS Native's
// own files (ui/PushNativeFiles.h), so its app and this page show the same.
#pragma once

#include <QByteArray>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

#include <deque>
#include <functional>

class QProcess;

namespace veyra::ui {

class PushNativeMode : public QObject {
    Q_OBJECT
    // PushFPS Native's app and DLL are in <PushFPS folder>\native.
    Q_PROPERTY(bool installed READ installed NOTIFY changed)
    Q_PROPERTY(QString version READ version NOTIFY changed)
    // This PushFPS can download and install the package itself (an installed PushFPS: its installer is beside it).
    Q_PROPERTY(bool packageAvailable READ packageAvailable NOTIFY changed)
    // The PushFPS Native release this PushFPS installs (brand::kNativeVersion).
    Q_PROPERTY(QString pinnedVersion READ pinnedVersion CONSTANT)
    Q_PROPERTY(bool busy READ busy NOTIFY changed)
    Q_PROPERTY(bool packageBusy READ packageBusy NOTIFY changed)
    Q_PROPERTY(QString message READ message NOTIFY changed)
    Q_PROPERTY(bool messageBad READ messageBad NOTIFY changed)
    // The single-player safety notice was read (shared with PushFPS Native's own app).
    Q_PROPERTY(bool accepted READ accepted NOTIFY changed)
    // [{exe, name, folder, checked, checking, code, readable, x64, graphics, likelySupported, antiCheat, bySteam,
    //   dxgi: none|ours|other, version, chain, blocker32, steamGame, steamAppId, steamInfoRead, steamName,
    //   onlineToo, onlineReason}]
    Q_PROPERTY(QVariantList games READ games NOTIFY changed)

public:
    explicit PushNativeMode(QObject* parent = nullptr);
    ~PushNativeMode() override;

    bool installed() const;
    QString version() const;
    bool packageAvailable() const;
    QString pinnedVersion() const;
    bool busy() const { return busy_; }
    bool packageBusy() const { return packageBusy_; }
    QString message() const { return message_; }
    bool messageBad() const { return messageBad_; }
    bool accepted() const { return accepted_; }
    QVariantList games() const { return games_; }

    // Reads the package state and the list of games again, and checks every game.
    Q_INVOKABLE void refresh();
    Q_INVOKABLE void acceptNotice();
    Q_INVOKABLE void addGame();                         // a file dialog
    Q_INVOKABLE void addGamePath(const QString& exe);
    Q_INVOKABLE void forgetGame(const QString& exe);
    Q_INVOKABLE void checkGame(const QString& exe);
    Q_INVOKABLE void install(const QString& exe, bool keepOther, bool playsOffline);
    Q_INVOKABLE void remove(const QString& exe);
    // The settings PushFPS shows for a game ({FrameGeneration: 2, NativeHDR: 1, ...}), and one written.
    Q_INVOKABLE QVariantMap settings(const QString& exe) const;
    Q_INVOKABLE void setSetting(const QString& exe, const QString& key, double value);
    Q_INVOKABLE void openApp();
    Q_INVOKABLE void openFolder(const QString& exe);
    Q_INVOKABLE void openWebsite();
    // The package itself: download and install it, or take it out again.
    Q_INVOKABLE void installPackage();
    Q_INVOKABLE void removePackage();

signals:
    void changed();
    void settingsChanged(const QString& exe);

private:
    struct Job {
        QStringList args;
        std::function<void(int code, const QByteArray& out)> done;
        bool elevateOnDenied = false;
    };
    QString appDir() const;
    QString nativeDir() const;
    QString nativeExe() const;
    QString dataDir() const;
    QString settingsPath(const QString& exe) const;
    void loadList();
    void saveList();
    void setMessage(const QString& text, bool bad);
    void run(Job job);
    void next();
    void runElevated(const QStringList& args, std::function<void(int)> done);
    void runInstaller(const QStringList& args, const QString& doing);
    int indexOf(const QString& exe) const;
    void setGame(const QString& exe, const QVariantMap& values);
    QString resultText(int code, bool installing) const;

    QVariantList games_;
    bool accepted_ = false;
    bool busy_ = false;
    bool packageBusy_ = false;
    QString message_;
    bool messageBad_ = false;
    std::deque<Job> queue_;
    QProcess* process_ = nullptr;
    bool elevating_ = false;
};

}  // namespace veyra::ui
