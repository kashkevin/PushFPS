// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
#include "veyra/ui/PushNativeMode.h"

#include "veyra/Brand.h"
#include "veyra/Log.h"
#include "veyra/ui/PushNativeFiles.h"

#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QProcess>
#include <QSaveFile>
#include <QTimer>
#include <QUrl>

#include <windows.h>
#include <shellapi.h>

#include <thread>

namespace veyra::ui {

namespace {

QByteArray readSmall(const QString& path, qint64 cap) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly) || f.size() > cap) return {};
    return f.readAll();
}

bool writeAtomically(const QString& path, const QByteArray& data) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly)) return false;
    f.write(data);
    return f.commit();
}

// One command-line argument for ShellExecuteEx (a path never holds a quote on Windows).
QString quoted(const QString& a) { return a.contains(QLatin1Char(' ')) || a.isEmpty() ? QLatin1Char('"') + a + QLatin1Char('"') : a; }

void hideWindow(QProcess* p) {
    p->setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments* a) { a->flags |= CREATE_NO_WINDOW; });
}

}  // namespace

PushNativeMode::PushNativeMode(QObject* parent) : QObject(parent) { loadList(); }

PushNativeMode::~PushNativeMode() {
    if (process_) {
        process_->disconnect(this);
        process_->kill();
        process_->waitForFinished(2000);
    }
}

QString PushNativeMode::appDir() const { return QCoreApplication::applicationDirPath(); }
QString PushNativeMode::nativeDir() const { return appDir() + QStringLiteral("/native"); }
QString PushNativeMode::nativeExe() const { return nativeDir() + QStringLiteral("/PushFPS Native.exe"); }

QString PushNativeMode::dataDir() const {
    const QString local = qEnvironmentVariable("LOCALAPPDATA");
    return (local.isEmpty() ? QDir::homePath() + QStringLiteral("/AppData/Local") : local) + QStringLiteral("/PushFPS Native");
}

QString PushNativeMode::settingsPath(const QString& exe) const {
    const std::wstring name = native::safeName(QFileInfo(exe).fileName().toStdWString());
    return dataDir() + QStringLiteral("/games/") + QString::fromStdWString(name) + QStringLiteral(".ini");
}

bool PushNativeMode::installed() const {
    return QFileInfo::exists(nativeExe()) && QFileInfo::exists(nativeDir() + QStringLiteral("/pushfps-native-dxgi.dll"));
}

QString PushNativeMode::version() const {
    if (!installed()) return {};
    // Written by Install-PushFPS.ps1: "PushFPS Native 1.0.1" on its first line.
    const QString first = QString::fromUtf8(readSmall(nativeDir() + QStringLiteral("/PUSHFPS-NATIVE-VERSION.txt"), 4096)).section(QLatin1Char('\n'), 0, 0).trimmed();
    return first.startsWith(QStringLiteral("PushFPS Native ")) ? first.mid(15) : QString();
}

bool PushNativeMode::packageAvailable() const { return QFileInfo::exists(appDir() + QStringLiteral("/Install-PushFPS.ps1")); }
QString PushNativeMode::pinnedVersion() const { return QString::fromLatin1(brand::kNativeVersion); }

void PushNativeMode::setMessage(const QString& text, bool bad) {
    message_ = text;
    messageBad_ = bad;
    emit changed();
}

void PushNativeMode::loadList() {
    const native::AppList a = native::parseApp(readSmall(dataDir() + QStringLiteral("/app.ini"), 1 << 20).toStdString());
    accepted_ = a.accepted;
    QVariantList fresh;
    for (const std::string& g : a.games) {
        const QString exe = QString::fromStdString(g);
        const int at = indexOf(exe);
        QVariantMap m = at >= 0 ? games_[at].toMap() : QVariantMap{};
        m.insert(QStringLiteral("exe"), exe);
        m.insert(QStringLiteral("name"), QFileInfo(exe).fileName());
        m.insert(QStringLiteral("folder"), QDir::toNativeSeparators(QFileInfo(exe).absolutePath()));
        if (!m.contains(QStringLiteral("checked"))) m.insert(QStringLiteral("checked"), false);
        fresh.push_back(m);
    }
    games_ = fresh;
}

void PushNativeMode::saveList() {
    native::AppList a;
    a.accepted = accepted_;
    for (const QVariant& v : games_) a.games.push_back(v.toMap().value(QStringLiteral("exe")).toString().toStdString());
    writeAtomically(dataDir() + QStringLiteral("/app.ini"), QByteArray::fromStdString(native::writeApp(a)));
}

int PushNativeMode::indexOf(const QString& exe) const {
    for (int k = 0; k < games_.size(); ++k)
        if (games_[k].toMap().value(QStringLiteral("exe")).toString().compare(exe, Qt::CaseInsensitive) == 0) return k;
    return -1;
}

void PushNativeMode::setGame(const QString& exe, const QVariantMap& values) {
    const int at = indexOf(exe);
    if (at < 0) return;
    QVariantMap m = games_[at].toMap();
    for (auto it = values.begin(); it != values.end(); ++it) m.insert(it.key(), it.value());
    games_[at] = m;
    emit changed();
}

void PushNativeMode::refresh() {
    loadList();
    emit changed();
    if (!installed()) return;
    for (const QVariant& v : games_) checkGame(v.toMap().value(QStringLiteral("exe")).toString());
}

void PushNativeMode::acceptNotice() {
    loadList();
    accepted_ = true;
    saveList();
    emit changed();
}

void PushNativeMode::addGame() {
    const QString exe = QFileDialog::getOpenFileName(nullptr, tr("选择启动游戏的程序"), QString(), tr("程序 (*.exe)"));
    if (!exe.isEmpty()) addGamePath(exe);
}

void PushNativeMode::addGamePath(const QString& path) {
    const QString exe = QDir::toNativeSeparators(QFileInfo(path).absoluteFilePath());
    if (!exe.endsWith(QStringLiteral(".exe"), Qt::CaseInsensitive) || !QFileInfo(exe).isFile()) return;
    loadList();
    if (indexOf(exe) < 0) {
        if (games_.size() >= 500) return;
        QVariantMap m{{QStringLiteral("exe"), exe}, {QStringLiteral("name"), QFileInfo(exe).fileName()},
                      {QStringLiteral("folder"), QDir::toNativeSeparators(QFileInfo(exe).absolutePath())}, {QStringLiteral("checked"), false}};
        games_.push_back(m);
        saveList();
        emit changed();
    }
    checkGame(exe);
}

void PushNativeMode::forgetGame(const QString& exe) {
    loadList();
    const int at = indexOf(exe);
    if (at < 0) return;
    games_.removeAt(at);
    saveList();
    emit changed();
}

void PushNativeMode::checkGame(const QString& exe) {
    if (!installed() || indexOf(exe) < 0) return;
    setGame(exe, {{QStringLiteral("checking"), true}});
    run({{QStringLiteral("--check"), exe, QStringLiteral("--json")},
         [this, exe](int code, const QByteArray& out) {
             QVariantMap values{{QStringLiteral("checking"), false}, {QStringLiteral("code"), code}};
             // The JSON line (PushFPS Native 1.0.1 and newer).
             const QList<QByteArray> lines = out.split('\n');
             for (auto it = lines.crbegin(); it != lines.crend(); ++it) {
                 const QByteArray line = it->trimmed();
                 if (!line.startsWith('{')) continue;
                 const QJsonObject o = QJsonDocument::fromJson(line).object();
                 if (o.value(QStringLiteral("schema")).toInt() != 1) break;
                 for (auto f = o.begin(); f != o.end(); ++f) values.insert(f.key(), f.value().toVariant());
                 values.insert(QStringLiteral("checked"), true);
                 break;
             }
             setGame(exe, values);
         }});
}

QString PushNativeMode::resultText(int code, bool installing) const {
    switch (code) {
    case 0:
        return installing ? tr("已安装。启动游戏后按 Ctrl+Shift+N 打开 PushFPS Native 的设置。") : tr("已移除，游戏已恢复原样。");
    case -1: return tr("没有获得管理员权限，没有做任何更改。");
    case 3: return tr("未安装：发现了反作弊或在线保护。PushFPS Native 只用于没有反作弊的单人游戏。");
    case 4: return tr("未安装：这是 32 位程序，PushFPS Native 只支持 64 位。");
    case 6: return tr("这个游戏旁边已有另一个模组的 dxgi.dll。可以选择保留它，或者先把它移除。");
    case 7: return tr("未安装：同一文件夹里有 32 位程序，旁边放了 64 位的 dxgi.dll 后它将无法启动。");
    case 8: return tr("未安装：这个游戏也能在线游玩。确认你会离线游玩后才能安装。");
    default: return tr("没有成功。游戏可能正在运行，或者这个文件夹需要管理员权限。");
    }
}

void PushNativeMode::install(const QString& exe, bool keepOther, bool playsOffline) {
    if (!installed()) return;
    QStringList args{QStringLiteral("--install"), exe};
    if (keepOther) args << QStringLiteral("--keep-other");
    if (playsOffline) args << QStringLiteral("--offline");
    veyra::log::info("push-native", "install requested");
    run({args, [this, exe](int code, const QByteArray&) {
             setMessage(resultText(code, true), code != 0);
             checkGame(exe);
         }, true});
}

void PushNativeMode::remove(const QString& exe) {
    if (!installed()) return;
    veyra::log::info("push-native", "remove requested");
    run({{QStringLiteral("--remove"), exe}, [this, exe](int code, const QByteArray&) {
             setMessage(resultText(code, false), code != 0);
             checkGame(exe);
         }, true});
}

QVariantMap PushNativeMode::settings(const QString& exe) const {
    const std::string text = readSmall(settingsPath(exe), 64 * 1024).toStdString();
    QVariantMap m;
    for (const native::Key& k : native::keys()) m.insert(QString::fromLatin1(k.name), native::value(text, k.name));
    return m;
}

void PushNativeMode::setSetting(const QString& exe, const QString& key, double value) {
    if (!native::find(key.toStdString())) return;
    const QString path = settingsPath(exe);
    const std::string text = readSmall(path, 64 * 1024).toStdString();
    const std::string next = native::withValue(text, key.toStdString(), value);
    if (next != text && !writeAtomically(path, QByteArray::fromStdString(next))) {
        setMessage(tr("设置没有保存：无法写入 %1").arg(QDir::toNativeSeparators(path)), true);
        return;
    }
    emit settingsChanged(exe);
}

void PushNativeMode::openApp() {
    if (installed()) QProcess::startDetached(nativeExe(), {}, nativeDir());
}

void PushNativeMode::openFolder(const QString& exe) {
    QProcess::startDetached(QStringLiteral("explorer.exe"), {QStringLiteral("/select,") + QDir::toNativeSeparators(exe)});
}

void PushNativeMode::openWebsite() { QDesktopServices::openUrl(QUrl(QString::fromLatin1(brand::kNativeWebsiteUrl))); }

// ---- PushFPS Native's app, one command at a time ----

void PushNativeMode::run(Job job) {
    queue_.push_back(std::move(job));
    if (!process_ && !elevating_) next();
}

void PushNativeMode::next() {
    if (queue_.empty()) {
        if (busy_) { busy_ = false; emit changed(); }
        return;
    }
    if (!busy_) { busy_ = true; emit changed(); }
    Job job = std::move(queue_.front());
    queue_.pop_front();
    process_ = new QProcess(this);
    hideWindow(process_);
    process_->setProgram(nativeExe());
    process_->setArguments(job.args);
    process_->setWorkingDirectory(nativeDir());
    connect(process_, &QProcess::finished, this, [this, job](int exitCode, QProcess::ExitStatus status) {
        const QByteArray out = process_->readAllStandardOutput();
        process_->deleteLater();
        process_ = nullptr;
        const int code = status == QProcess::NormalExit ? exitCode : 1;
        if (code == 5 && job.elevateOnDenied) {
            // The game's folder needs administrator rights: Windows asks, for this one command.
            runElevated(job.args, [this, job](int elevatedCode) {
                job.done(elevatedCode, {});
                next();
            });
            return;
        }
        job.done(code, out);
        next();
    });
    connect(process_, &QProcess::errorOccurred, this, [this, job](QProcess::ProcessError e) {
        if (e != QProcess::FailedToStart || !process_) return;
        process_->deleteLater();
        process_ = nullptr;
        setMessage(tr("PushFPS Native 的程序无法启动。请在设置中重新安装它。"), true);
        job.done(1, {});
        next();
    });
    process_->start();
}

void PushNativeMode::runElevated(const QStringList& args, std::function<void(int)> done) {
    elevating_ = true;
    QString params;
    for (const QString& a : args) params += (params.isEmpty() ? QString() : QStringLiteral(" ")) + quoted(a);
    const std::wstring file = QDir::toNativeSeparators(nativeExe()).toStdWString();
    const std::wstring p = params.toStdWString();
    const std::wstring dir = QDir::toNativeSeparators(nativeDir()).toStdWString();
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof info;
    info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    info.lpVerb = L"runas";
    info.lpFile = file.c_str();
    info.lpParameters = p.c_str();
    info.lpDirectory = dir.c_str();
    info.nShow = SW_HIDE;
    // The prompt in front of PushFPS when PushFPS is in front.
    HWND front = GetForegroundWindow();
    DWORD pid = 0;
    if (front) GetWindowThreadProcessId(front, &pid);
    info.hwnd = pid == GetCurrentProcessId() ? front : nullptr;
    if (!ShellExecuteExW(&info) || !info.hProcess) {
        elevating_ = false;
        done(-1);
        return;
    }
    QPointer<PushNativeMode> self(this);
    HANDLE process = info.hProcess;
    std::thread([self, process, done]() {
        WaitForSingleObject(process, INFINITE);
        DWORD code = 1;
        GetExitCodeProcess(process, &code);
        CloseHandle(process);
        QMetaObject::invokeMethod(qApp, [self, code, done]() {
            if (!self) return;
            self->elevating_ = false;
            done(int(code));
        }, Qt::QueuedConnection);
    }).detach();
}

// ---- The package: Install-PushFPS.ps1 beside PushFPS.exe, hidden ----

void PushNativeMode::runInstaller(const QStringList& args, const QString& doing) {
    if (packageBusy_) return;
    const QString script = appDir() + QStringLiteral("/Install-PushFPS.ps1");
    if (!QFileInfo::exists(script)) {
        setMessage(tr("这个 PushFPS 不是用安装程序安装的，所以无法在这里下载 PushFPS Native。请运行 Install-PushFPS.cmd。"), true);
        return;
    }
    packageBusy_ = true;
    setMessage(doing, false);
    auto* p = new QProcess(this);
    hideWindow(p);
    const QString powershell = QDir::fromNativeSeparators(qEnvironmentVariable("SystemRoot")) + QStringLiteral("/System32/WindowsPowerShell/v1.0/powershell.exe");
    p->setProgram(QFileInfo::exists(powershell) ? powershell : QStringLiteral("powershell.exe"));
    p->setArguments(QStringList{QStringLiteral("-NoProfile"), QStringLiteral("-ExecutionPolicy"), QStringLiteral("Bypass"), QStringLiteral("-File"),
                                QDir::toNativeSeparators(script)} + args +
                    QStringList{QStringLiteral("-InstallDir"), QDir::toNativeSeparators(appDir())});
    const bool installing = args.contains(QStringLiteral("-NativeOnly"));
    connect(p, &QProcess::finished, this, [this, p, installing](int code, QProcess::ExitStatus status) {
        p->deleteLater();
        packageBusy_ = false;
        const bool ok = status == QProcess::NormalExit && code == 0;
        veyra::log::info("push-native", std::string(installing ? "package install " : "package removal ") + (ok ? "finished" : "failed"));
        if (installing) setMessage(ok ? tr("PushFPS Native 已安装。侧栏里现在有 Native 模式。") : tr("PushFPS Native 没有安装成功。请检查网络连接后再试。"), !ok);
        else setMessage(ok ? tr("PushFPS Native 已从 PushFPS 中移除。") : tr("PushFPS Native 没有移除成功：它的文件可能正在使用中。"), !ok);
        if (ok && installing) refresh();
        else emit changed();
    });
    connect(p, &QProcess::errorOccurred, this, [this, p](QProcess::ProcessError e) {
        if (e != QProcess::FailedToStart) return;
        p->deleteLater();
        packageBusy_ = false;
        setMessage(tr("PowerShell 无法启动，所以无法安装 PushFPS Native。"), true);
    });
    p->start();
}

void PushNativeMode::installPackage() {
    veyra::log::info("push-native", "package install requested");
    runInstaller({QStringLiteral("-NativeOnly")}, tr("正在下载并安装 PushFPS Native…"));
}

void PushNativeMode::removePackage() {
    // Games PushFPS Native is installed in keep it (it works on its own); taking out the package would leave
    // no way here to change or remove it, so they come first.
    QStringList still;
    for (const QVariant& v : games_) {
        const QVariantMap m = v.toMap();
        if (m.value(QStringLiteral("dxgi")).toString() == QStringLiteral("ours")) still << m.value(QStringLiteral("name")).toString();
    }
    if (!still.isEmpty()) {
        setMessage(tr("请先在 Native 模式里把 PushFPS Native 从这些游戏中移除：%1").arg(still.join(QStringLiteral(", "))), true);
        return;
    }
    veyra::log::info("push-native", "package removal requested");
    runInstaller({QStringLiteral("-RemoveNative")}, tr("正在移除 PushFPS Native…"));
}

}  // namespace veyra::ui
