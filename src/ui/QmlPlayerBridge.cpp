// QML bridge: Core responsibilities.
#include "QmlPlayerBridge_p.h"
#include <QCoreApplication>
#include <QTimer>
#include "veyra/pushflow/PushFlowBackend.h"
#include "veyra/engine/PushHardwareProfiles.h"
#include "veyra/engine/PushStreamOverlay.h"
#include "veyra/engine/PushClean.h"
#include "veyra/engine/PushLowDelay.h"
#include "veyra/engine/PushLegacyEnv.h"
#include "veyra/engine/PushDeviceLossResume.h"
#include "veyra/engine/MicrophoneCapture.h"
#include "veyra/ui/NvidiaVrrProfileController.h"

namespace veyra::ui {
namespace {
bool prepareStartupPreset(const engine::PresetEntry& entry, engine::ChainSession& session,
                          engine::EnhancementSettings& settings, QString& error) {
    if (!session.select(entry.kind)) {
        error = QObject::tr("默认预设的编辑模式无效");
        return false;
    }
    auto& configuration = session.configurations[size_t(entry.kind)];
    configuration.apply(settings);
    if (entry.kind == engine::ChainMode::List) {
        auto chain = configuration.chain;
        const auto result = engine::PresetLibrary::applyToChain(entry, chain, settings);
        if (!result.accepted) { error = uiText(result.message); return false; }
        configuration = engine::ChainConfiguration::capture(chain, settings);
    } else {
        engine::NodeEditorDocument document;
        if (configuration.editor) document = *configuration.editor;
        else {
            document.nodes = configuration.chain;
            const auto result = document.layout.initialize(document.nodes);
            if (!result.accepted) { error = uiText(result.message); return false; }
        }
        if (!document.globals)
            document.globals = static_cast<const engine::ChainGlobalSettings&>(configuration);
        auto draftSettings = settings;
        const auto result = engine::PresetLibrary::applyToEditor(entry, document, draftSettings);
        if (!result.accepted) { error = uiText(result.message); return false; }
        auto runtime = configuration.chain;
        const auto projected = document.layout.project(document.nodes, runtime);
        if (!projected.accepted) {
            uint32_t end = document.layout.inputNext;
            while (end > engine::NodeGraphLayout::Output)
                end = document.layout.next[size_t(document.layout.indexOf(document.nodes, end))];
            if (end != engine::NodeGraphLayout::Input) { error = uiText(projected.message); return false; }
            runtime = configuration.chain;
        } else {
            document.globals->apply(settings);
            engine::fromChain(runtime, settings);
        }
        settings.audioSync = draftSettings.audioSync;
        settings.audioOffsetMs = draftSettings.audioOffsetMs;
        settings.content = draftSettings.content;
        configuration = engine::ChainConfiguration::capture(runtime, settings);
        configuration.editor = std::make_shared<engine::NodeEditorDocument>(std::move(document));
    }
    if (!session.valid() || !settings.validate().empty()) {
        error = QObject::tr("默认预设参数无效，已保留恢复会话");
        return false;
    }
    return true;
}
} // namespace
QmlPlayerBridge::QmlPlayerBridge(engine::EngineController& engine, std::filesystem::path dataDirectory,
                                QObject* parent)
    : QObject(parent), impl_(std::make_unique<Impl>(engine, std::move(dataDirectory))) {
    connect(this,&QmlPlayerBridge::mediaOpenRequested,this,[this]{
        endExclusionMove(false);impl_->exclusionSelected=-1;beginProtectionDraw(QString{});
        emit protectionChanged();
    });
    auto* vrrProfile = new NvidiaVrrProfileController(impl_->dataDir, this);
    nvidiaVrrProfile_ = vrrProfile;
    connect(vrrProfile, &NvidiaVrrProfileController::notice, this, &QmlPlayerBridge::notice);
    connect(this, &QmlPlayerBridge::preferencesChanged, vrrProfile, &NvidiaVrrProfileController::changed);
    auto* checker = new UpdateChecker(version(), this);
    updates_ = checker;
    // Slipstream: a development build (CMake SLIPSTREAM_BUILD) or VEYRA_EXP_RP_NO_UPDATE never asks for,
    // offers or installs the official project's releases; an official build is unchanged (UpdatePolicy.h).
#ifdef VEYRA_SLIPSTREAM_BUILD
    constexpr bool slipstreamBuild = true;
#else
    constexpr bool slipstreamBuild = false;
#endif
    const QByteArray noUpdate = qgetenv("VEYRA_EXP_RP_NO_UPDATE");
    checker->setPolicy(updatePolicy(slipstreamBuild, qEnvironmentVariableIsSet("VEYRA_EXP_RP_NO_UPDATE"),
                                    std::string_view(noUpdate.constData(), static_cast<std::size_t>(noUpdate.size()))));
    connect(checker, &UpdateChecker::notice, this, &QmlPlayerBridge::notice);
    // PushFPS signed updates: the verified installer is running; it waits for this process to exit.
    connect(checker, &UpdateChecker::quitForUpdate, this, [] {
        QTimer::singleShot(400, qApp, [] { QCoreApplication::quit(); });
    });
    impl_->playlist = new PlaylistModel(utf8Of((impl_->dataDir / L"playlist.v1.json").wstring()), this);
    connect(impl_->playlist, &PlaylistModel::playRequested, this, [this](const QString& path) {
        openPath(path);
        // Explicit playlist selection starts at the beginning; opening from
        // recent files retains the existing resume-position preference.
        impl_->resumeSession = 0;
    });
    connect(impl_->playlist, &PlaylistModel::error, this, [this](const QString& text) {
        veyra::log::warn("playlist", text.toStdString()); emit notice(text, true);
    });
    // The compute GPU decides which effects exist, so it is settled before
    // anything below samples the capabilities or restores the saved chain.
    impl_->loadPrefs();
    impl_->engine.setCaptureAudioMonitoring(impl_->prefBool("captureAudioMonitor",true));
    // The last volume (user 2026-11-08: it came back at 100% every launch).
    // Mute stays per session; profiles without the key keep 100%.
    if (impl_->prefs.contains(QStringLiteral("volume"))) {
        bool ok = false;
        const double saved = impl_->prefs.value(QStringLiteral("volume")).toDouble(&ok);
        if (ok && std::isfinite(saved) && saved >= 0.0 && saved <= 1.0) {
            impl_->engine.setVolume(float(saved), false);
            impl_->snapshot.volume = float(saved);
            veyra::log::info("ui-prefs", std::format("volume restored={:.3f}", saved));
        }
    }
    applyGameHotkeys();
    syncReplay();
    impl_->enumerateGpuAdapters();
    impl_->resolveGpuMonitor();
    impl_->applyComputeGpu();
    connect(this,&QmlPlayerBridge::snapshotChanged,this,
        [this,ceiling=fgMaxMultiplier(),text=fgProviderText()]() mutable {
            const auto nextCeiling=fgMaxMultiplier();const auto nextText=fgProviderText();
            if(nextCeiling==ceiling&&nextText==text)return;
            ceiling=nextCeiling;text=nextText;emit fgChoicesChanged();
        });
    connect(this,&QmlPlayerBridge::settingsChanged,this,&QmlPlayerBridge::fgChoicesChanged);
    auto* capabilityTimer=new QTimer(this);
    connect(capabilityTimer,&QTimer::timeout,this,[this,reported=currentEffectCapabilities(),priorityRevision=uint64_t(-1)]() mutable {
        if(gfx::gpuPriorityStatus().state==gfx::GpuPriorityState::Pending)gfx::applyRequestedGpuPriority();
        const auto priority=gfx::gpuPriorityStatus();
        if(priority.revision!=priorityRevision){priorityRevision=priority.revision;emit preferencesChanged();}
        const auto next=currentEffectCapabilities(true);
        // An action may have refreshed the cache before this tick. Compare with
        // the last reported map so that QML still learns about that change.
        if(next==reported)return;
        reported=next;emit effectCapabilitiesChanged();emit fgChoicesChanged();
    });
    capabilityTimer->start(2000);
    applyPreference(QStringLiteral("gpuPriority"));
    updateLiveCompanionCompat();
    applyPreference(QStringLiteral("prewarmEnhancement"));
    impl_->engine.setFullscreenMemoryProtection(impl_->prefBool("fullscreenMemoryProtection",false));
    connect(&impl_->exportQueue,&QmlExportQueueModel::changed,this,&QmlPlayerBridge::exportChanged);
    if (qApp) qApp->installEventFilter(this);
    // 游戏模式. The native filter also keeps windows shown during a monitor capture
    // out of that capture, so it is installed for every run.
    if (qApp) qApp->installNativeEventFilter(&impl_->game);
    impl_->displayChangeFilter.changed = &impl_->displayChanged;
    if (qApp) qApp->installNativeEventFilter(&impl_->displayChangeFilter);
    impl_->game.onEvent = [this](ui::GamePassthrough::Event event) {
        using E = ui::GamePassthrough::Event;
        switch (event) {
        case E::PanelHotkey: emit gameHotkey(0); break;
        case E::ExitHotkey:
        case E::ExitUnavailable:
            // Restore input before QML processes its fullscreen notification.
            impl_->gameRefused = true;
            impl_->gameInputShown = impl_->passthroughShown = false;
            emit gameModeChanged();
            impl_->game.apply(ui::GamePassthrough::Mode::Off);
            if (event == E::ExitHotkey) emit gameHotkey(1);
            else emit notice(tr("游戏模式键盘监听不可用，已退出鼠标穿透；请退出全屏后重试"), true);
            break;
        case E::HangReleased:
            // Publish Off before the foreground goes back to Veyra; stay out of
            // click-through until fullscreen is left.
            impl_->gameRefused = true;
            impl_->gameInputShown = impl_->passthroughShown = false;
            emit gameModeChanged();
            impl_->game.apply(ui::GamePassthrough::Mode::Off);
            emit gameModeStopped(tr("界面卡住超过 3 秒，已退出游戏模式")); break;
        // The game has the keyboard in game mode; the hook hands these over.
        case E::ScreenshotHotkey: takeScreenshot(); break;
        case E::RecordHotkey: toggleRecording(QStringLiteral("game-hotkey")); break;
        case E::ReplayHotkey: saveReplay(QStringLiteral("game-hotkey")); break;
        }
    };
    auto* gameBeat = new QTimer(this);
    connect(gameBeat, &QTimer::timeout, this, [this] {
        impl_->game.heartbeat();
        updateGameGeometry();
    });
    gameBeat->start(250);
#ifdef VEYRA_ENABLE_MOONLIGHT
    setupMoonlight();
#endif
#ifdef VEYRA_ENABLE_XBOX
    setupXbox();
#endif
    // Before anything opens: the renderer reads the output choice at start().
    applyPreference(QStringLiteral("language"));
    applyPreference(QStringLiteral("audioDevice"));
    applyPreference(QStringLiteral("audioForceStereo"));
    applyPreference(QStringLiteral("soundPreset"));
    applyPushMix();   // PushFPS streaming mode mixer (PushStudio.cpp)
    engine::setPushLiveCanvas(pushCanvas(0));   // PushFPS layout (Recording.cpp)
    applyPreference(QStringLiteral("nisSharpness"));
    applyPreference(QStringLiteral("pushSteadyDetail"));   // PushFPS (stream s12-pace): "Steadier fine detail" -> the presenter (PushDownscale.h)
    // PushFPS (stream s13-hud): HUD Guard's switch, the soft-edge rule and the evidence crops -> the graph (pipeline/PushHudSwitches.h)
    applyPreference(QStringLiteral("pushHudGuard"));
    applyPreference(QStringLiteral("pushHudGuardMark"));
    applyPreference(QStringLiteral("pushEvidence"));
    applyPreference(QStringLiteral("pushFlowHalf"));
    applyPreference(QStringLiteral("pushLanProfile"));   // PushFPS LAN profile -> the switch the next PS5 connection reads (PushSlipstream.cpp)
    applyPreference(QStringLiteral("pushSmoothTarget"));   // PushFPS Smoothness Mode -> the engine's target (PushSlipstream.cpp)
    applyPreference(QStringLiteral("pushSmartLink"));   // PushFPS SmartLink -> VEYRA_EXP_RP_SMARTLINK for the next PS5 connection (PushSmartLink.cpp)
    pushNeuralLoadChoice();   // PushFPS neural layer: whether the user picked a runtime, before the saved chain is restored (PushNeural.cpp)
    applyPreference(QStringLiteral("magewellLowLatency"));
    const bool presetsLoaded = impl_->facade.importLegacyStores();
    const auto presetNotice = uiText(impl_->facade.error());
    if (!presetNotice.isEmpty())
        QTimer::singleShot(0, this, [this, presetNotice, presetsLoaded] { emit notice(presetNotice, !presetsLoaded); });
    // Recent files, the last capture session and the shell preferences are saved
    // on every change; without this load they were written but never read back,
    // so every restart came up with an empty history. A damaged file is logged
    // and the defaults stand.
    if (!impl_->facade.loadPreferences())
        veyra::log::error("ui", "preferences not loaded: " + utf8Of(impl_->facade.error()).toStdString());
    auto restored = impl_->session;
    QString restoreError;
    if (!impl_->facade.loadChainSession(restored)) {
        restoreError = uiText(impl_->facade.error());
    } else {
        const auto migrationNotice = uiText(impl_->facade.error());
        if (!migrationNotice.isEmpty())
            QTimer::singleShot(0, this, [this, migrationNotice] { emit notice(migrationNotice, false); });
        const auto savedConfiguration = restored;
        QStringList disabled;
        for (auto& configuration : restored.configurations) {
            const auto reason = disableUnavailableEffects(configuration);
            if (!reason.isEmpty()) disabled << reason;
        }
        // PushFPS stream "laghunt": the original-runtime neural layer the checks above switched off, or that was held
        // off at an earlier start, stays off until the user switches it on (marker pushNrHeldOff; the saved session
        // keeps his choice). This does not undo a saved layer that is on with a working runtime. PushNeural.cpp.
        if (pushNeuralStartupHold(restored, savedConfiguration, impl_->prefs) && !impl_->savePrefs())
            veyra::log::warn("ui-prefs", "neural layer marker not saved");
        if (!disabled.isEmpty()) {
            const auto message = tr("已关闭当前硬件或包不支持的效果，参数仍保留：") + disabled.join("; ");
            veyra::log::warn("effect-availability", message.toStdString());
            QTimer::singleShot(0, this, [this, message] { emit notice(message, false); });
        }
        auto settings = impl_->facade.pendingSettings();
        const auto& configuration = restored.configurations[size_t(restored.active)];
        configuration.apply(settings);
        const auto previous = impl_->facade.pendingSettings();
        if (settings.validate().empty() && impl_->facade.applySettings(settings,engine::runtimeOrder(configuration.chain))) {
            impl_->session = restored;
            // Persist a repaired backend as well as the active mode. Otherwise
            // every restart reloads the unavailable DLSS value again.
            impl_->savedSession = savedConfiguration;
            impl_->restoreConfiguration(configuration);
            impl_->options = engine::PlayerOptions::from(settings,engine::runtimeOrder(impl_->activeRuntime()));
            impl_->revalidate();
        } else {
            impl_->facade.setPending(previous);
            restoreError = tr("模式会话未被引擎接受，保留初始状态");
        }
    }
    bool defaultFlowApplied = false;
    if (!restoreError.isEmpty()) {
        veyra::log::error("ui-session", restoreError.toStdString());
        QTimer::singleShot(0, this, [this, restoreError] { emit notice(restoreError, true); });
    } else if (presetsLoaded) {
        const auto defaultIndex = impl_->facade.presets().defaultIndex();
        if (defaultIndex) {
            const auto before = impl_->currentSession();
            auto candidate = before;
            auto settings = impl_->facade.pendingSettings();
            QString error;
            const auto& entry = impl_->facade.presets().entries()[*defaultIndex];
            if (!prepareStartupPreset(entry, candidate, settings, error)) {
                veyra::log::error("ui-preset", error.toStdString());
            } else {
                auto& configuration = candidate.configurations[size_t(candidate.active)];
                const auto disabled = disableUnavailableEffects(configuration);
                configuration.apply(settings);
                if (!disabled.isEmpty()) veyra::log::warn("effect-availability", "default preset disabled: " + disabled.toStdString());
            if (!impl_->facade.applySettings(settings,
                                                    engine::runtimeOrder(candidate.configurations[size_t(candidate.active)].chain))) {
                error = tr("引擎未接受默认预设，已保留恢复会话");
            } else {
                impl_->session = candidate;
                impl_->restoreConfiguration(candidate.configurations[size_t(candidate.active)]);
                impl_->revalidate();
                impl_->options = engine::PlayerOptions::from(settings, engine::runtimeOrder(impl_->activeRuntime()));
                defaultFlowApplied = entry.flow.has_value() &&
                    (entry.contents & engine::presetContentMask(engine::PresetContent::Flow));
                if (defaultFlowApplied) {
                    impl_->prefs[QStringLiteral("contentRate")] = int(settings.content);
                    if (!impl_->savePrefs()) veyra::log::warn("ui-prefs", "default preset content cadence not saved");
                }
                if (candidate != before && !impl_->facade.saveChainSession(candidate))
                    error = tr("默认预设已应用，但会话保存失败：") + uiText(impl_->facade.error());
                else impl_->savedSession = candidate;
            }
            }
            if (!error.isEmpty())
                QTimer::singleShot(0, this, [this, error] { emit notice(error, true); });
        }
    }
    // These controls are global, outside either effect chain. Restore them
    // from shell preferences after the session; old profiles keep defaults.
    {
        auto s = impl_->facade.pendingSettings();
        const auto& p = impl_->prefs;
        bool changed = false;
        if (p.contains(QStringLiteral("audioSync"))) {
            const int m = p.value(QStringLiteral("audioSync")).toInt();
            if (m >= 0 && m <= 2 && int(s.audioSync) != m) { s.audioSync = static_cast<engine::AudioSyncMode>(m); changed = true; }
        }
        if (p.contains(QStringLiteral("audioOffsetMs"))) {
            const int ms = p.value(QStringLiteral("audioOffsetMs")).toInt();
            if (ms >= -250 && ms <= 250 && s.audioOffsetMs != ms) { s.audioOffsetMs = ms; changed = true; }
        }
        if (p.contains(QStringLiteral("edgeAegis"))) {
            const bool on = p.value(QStringLiteral("edgeAegis")).toBool();
            if (s.fgMotionRefine != on) { s.fgMotionRefine = on; changed = true; }
        }
        if (p.contains(QStringLiteral("dlssgPerformance"))) {
            const bool on = p.value(QStringLiteral("dlssgPerformance")).toBool();
            if (s.dlssgLite != on) { s.dlssgLite = on; changed = true; }
        }
        if (p.contains(QStringLiteral("vfgAutoRegulate"))) {
            const bool on = p.value(QStringLiteral("vfgAutoRegulate")).toBool();
            if (s.vfgAutoRegulate != on) { s.vfgAutoRegulate = on; changed = true; }
        }
        if (p.contains(QStringLiteral("pacingRepair"))) {
            const bool on = p.value(QStringLiteral("pacingRepair")).toBool();
            if (s.pacingRepair != on) { s.pacingRepair = on; changed = true; }
        }
        if (p.contains(QStringLiteral("hudLock"))) {
            const bool on = p.value(QStringLiteral("hudLock")).toBool();
            if (s.hudLock != on) { s.hudLock = on; changed = true; }
        }
        if (p.contains(QStringLiteral("turnAssist"))) {   // stream "s13-turn": unset = off
            const bool on = p.value(QStringLiteral("turnAssist")).toBool();
            if (s.turnAssist != on) { s.turnAssist = on; changed = true; }
        }
        if (p.contains(QStringLiteral("detailRestore"))) {   // Package 19 stream "motion": unset = off
            const bool on = p.value(QStringLiteral("detailRestore")).toBool();
            if (s.detailRestore != on) { s.detailRestore = on; changed = true; }
        }
        {
            // Package 15 "Lower delay" (PushLowDelay.h, pref pushLowDelay; unset = off): the engine's per-pair flag and the
            // graph-shape setting that makes the predicted-frame pass exist (applyPushLowDelay keeps both in step later).
            // Review 1 MUST 3: a saved "on" is switched off once at the first start of this version (pushLowDelayMigrate).
            const auto migration = engine::pushLowDelayMigrate(p.contains(QLatin1String(engine::kPushLowDelayResetFlag)),
                                                               p.value(QStringLiteral("pushLowDelay")).toBool(),
                                                               engine::pushLegacyRestored(engine::PushLegacyPart::LowDelayMigrate16, engine::pushEnvironment()));
            if (migration.writeFlag) {
                if (migration.logReset) impl_->prefs[QStringLiteral("pushLowDelay")] = false;
                impl_->prefs[QLatin1String(engine::kPushLowDelayResetFlag)] = true;
                if (!impl_->savePrefs()) veyra::log::warn("ui-prefs", "pushLowDelay one-time reset not saved");
                if (migration.logReset) veyra::log::info("ui-prefs", "pushLowDelay reset once for this version");
            }
            const bool on = migration.rowOn;
            engine::pushLowDelayShared().wanted.store(on, std::memory_order_relaxed);
            if (on) engine::pushLowDelayShared().passKept.store(true, std::memory_order_relaxed);   // Package 16, item 7
            if (s.lowDelay != on) { s.lowDelay = on; changed = true; }
        }
        if (p.contains(QStringLiteral("fgAdaptive"))) {
            const bool on = p.value(QStringLiteral("fgAdaptive")).toBool();
            if (s.fgAdaptive != on) { s.fgAdaptive = on; changed = true; }
        }
        {
            // PushFPS restoration (engine/PushClean.h, preference pushClean; unset = off): the stage exists
            // when the strength is above 0, and the graph reads the live values on every frame.
            const int strength = std::clamp(p.value(QStringLiteral("pushClean")).toInt(), 0, engine::kPushCleanMaxStrength);
            engine::setPushCleanLive(strength, p.value(QStringLiteral("pushCleanHud"), true).toBool(),
                                     static_cast<unsigned>(std::clamp(p.value(QStringLiteral("pushCleanParts"), int(engine::kPushCleanDefaultParts)).toInt(), 0, int(engine::kPushCleanPartsMask))));
            if (int(s.clean) != strength) { s.clean = static_cast<uint8_t>(strength); changed = true; }
        }
        if (!defaultFlowApplied && p.contains(QStringLiteral("contentRate"))) {
            const int rate = p.value(QStringLiteral("contentRate")).toInt();
            if(rate>=0&&rate<=int(engine::ContentRate::Capture60To30)){
                const auto mode=engine::currentContentRate(static_cast<engine::ContentRate>(rate));
                if(s.content!=mode){s.content=mode;changed=true;}
                if(rate!=int(mode)){
                    impl_->prefs[QStringLiteral("contentRate")]=int(mode);
                    if(!impl_->savePrefs())veyra::log::warn("ui-prefs","duplicate-removal mode migration not saved");
                }
            }
        }
        auto restoreHold = [&](const char* key, float& target) {
            if (!p.contains(QLatin1String(key))) return;
            bool ok = false;
            const double value = p.value(QLatin1String(key)).toDouble(&ok);
            if (ok && std::isfinite(value) && value >= 0 && value <= 1 && target != float(value)) {
                target = float(value); changed = true;
            }
        };
        restoreHold("nrHoldStrength", s.nrHoldStrength);
        restoreHold("nrHoldTolerance", s.nrHoldTolerance);
        if (p.contains(QStringLiteral("nrReuse"))) {
            const int value = p.value(QStringLiteral("nrReuse")).toInt();
            const auto mode = static_cast<engine::NrReuseMode>(value);
            if (value >= 0 && engine::validNrReuseMode(mode) && s.nrReuse != mode) { s.nrReuse = mode; changed = true; }
        }
        for(const auto& pair : {std::pair{"captureFlipVertical",&s.captureFlipVertical},std::pair{"captureForceSdr",&s.forceSdrPreview}})
            if(p.contains(QLatin1String(pair.first))){const bool value=p.value(QLatin1String(pair.first)).toBool();changed|=*pair.second!=value;*pair.second=value;}
        if(p.contains("captureAudioIngress")){const int value=p.value("captureAudioIngress").toInt();if(value>=0&&value<=2){changed|=int(s.captureAudio)!=value;s.captureAudio=static_cast<engine::CaptureAudioIngress>(value);}}
        if(p.contains("captureBufferMode")){const int value=p.value("captureBufferMode").toInt();if(value>=0&&value<=2){changed|=int(s.captureBuffer)!=value;s.captureBuffer=static_cast<source::CaptureBufferMode>(value);}}
        if (changed && !impl_->commit(std::move(s))) veyra::log::warn("ui-prefs", "saved global controls not accepted");
    }
    // Presentation (低延迟队列 / 显示同步 / 输出上限) and the picture aspect.
    {
        const auto saved = impl_->prefs.value(QStringLiteral("presentation")).toMap();
        auto& pr = impl_->presentation;
        pr.hdrFgCompatibility = impl_->prefBool("hdrFgCompatibility", false);
        if (!saved.isEmpty()) {
            pr.enabled = saved.value(QStringLiteral("lowQueue")).toBool();
            // Before NVIDIA-specific choices, the low queue meant On on NVIDIA.
            const int savedLatency=saved.value(QStringLiteral("nvidiaLowLatency"),pr.enabled&&nvidiaLowLatencyAvailable()?1:0).toInt();
            pr.nvidiaLowLatency=engine::savedNvidiaLowLatency(savedLatency);
            if(savedLatency!=int(pr.nvidiaLowLatency)){
                auto migrated=saved;migrated[QStringLiteral("nvidiaLowLatency")]=int(pr.nvidiaLowLatency);
                impl_->prefs[QStringLiteral("presentation")]=migrated;
                if(!impl_->savePrefs())veyra::log::warn("ui-prefs","retired NVIDIA latency mode migration not saved");
            }
            engine::syncNvidiaLowLatencyQueue(pr,nvidiaLowLatencyAvailable());
            pr.display = static_cast<engine::DisplaySync>(std::clamp(saved.value(QStringLiteral("display")).toInt(), 0, 2));
            pr.outputRate = static_cast<engine::OutputRateMode>(std::clamp(saved.value(QStringLiteral("outputRate")).toInt(), 0, 2));
            pr.customFps = std::clamp(saved.value(QStringLiteral("customFps"), 60.0).toDouble(), 1.0, 1000.0);
            pr.variableRefresh = saved.value(QStringLiteral("vrr")).toBool();
        }
        // PushFPS 2.9.7: smooth frame pacing becomes the default, once. With frame generation the
        // output runs near the refresh rate, and Automatic's Present(0,0) replaces a frame not
        // shown yet, so a generated frame is skipped and the next refresh repeats one (live play
        // looked rougher than recordings: field report 2026-11-16). V-Sync + a variable refresh
        // request + an output cap at the display shows every frame once. Only a display sync
        // still on its Automatic default is changed; the quick setup switch turns it back off.
        if (!impl_->prefs.contains(QStringLiteral("pushSmoothPacing"))) {
            const bool apply = pr.display == engine::DisplaySync::Automatic;
            if (apply) {
                pr.display = engine::DisplaySync::Vsync;
                pr.variableRefresh = true;
                if (pr.outputRate == engine::OutputRateMode::Off) pr.outputRate = engine::OutputRateMode::FollowDisplay;
                impl_->prefs[QStringLiteral("presentation")] = QVariantMap{
                    {"lowQueue", pr.enabled}, {"nvidiaLowLatency", int(pr.nvidiaLowLatency)}, {"display", int(pr.display)},
                    {"outputRate", int(pr.outputRate)}, {"customFps", pr.customFps}, {"vrr", pr.variableRefresh}};
            }
            impl_->prefs[QStringLiteral("pushSmoothPacing")] = apply;
            if (!impl_->savePrefs()) veyra::log::warn("ui-prefs", "smooth frame pacing default not saved");
            veyra::log::info("ui-presentation", std::format("smooth frame pacing default applied={} display={} outputRate={} variableRefresh={}",
                apply, int(pr.display), int(pr.outputRate), pr.variableRefresh));
        }
        // 3.1.6, once more: a 60 FPS target turned the old switch off (it needed the follow-the-display
        // cap) and live play skipped frames the recording kept (field report 2026-11-17). Any display sync
        // still on Automatic gets V-Sync and a VRR request once; a chosen cap stays.
        if (!impl_->prefs.contains(QStringLiteral("pushSmoothPacing2"))) {
            const bool apply = pr.display == engine::DisplaySync::Automatic;
            if (apply) {
                pr.display = engine::DisplaySync::Vsync;
                pr.variableRefresh = true;
                if (pr.outputRate == engine::OutputRateMode::Off) pr.outputRate = engine::OutputRateMode::FollowDisplay;
                impl_->prefs[QStringLiteral("presentation")] = QVariantMap{
                    {"lowQueue", pr.enabled}, {"nvidiaLowLatency", int(pr.nvidiaLowLatency)}, {"display", int(pr.display)},
                    {"outputRate", int(pr.outputRate)}, {"customFps", pr.customFps}, {"vrr", pr.variableRefresh}};
                impl_->prefs[QStringLiteral("pushSmoothPacing")] = true;
            }
            impl_->prefs[QStringLiteral("pushSmoothPacing2")] = apply;
            if (!impl_->savePrefs()) veyra::log::warn("ui-prefs", "smooth frame pacing 3.1.6 default not saved");
            veyra::log::info("ui-presentation", std::format("smooth frame pacing 3.1.6 default applied={} display={} outputRate={} variableRefresh={}",
                apply, int(pr.display), int(pr.outputRate), pr.variableRefresh));
        }
        if (pr.valid()) impl_->engine.requestPresentation(pr);
        impl_->aspectMode = std::clamp(impl_->prefs.value(QStringLiteral("aspect")).toInt(), 0, 6);
    }
    // PushFPS crash guard (PushFlowBackend.h): PushFPS stopped inside PushFlow last time. Switch to
    // another method before anything connects, so the next connect does not crash again.
    if (pushflow::crashedLastTime()) {
        pushflow::clearCrashMarker();
        if (settings().frameGenerationBackend == engine::FrameGenerationBackend::PushFlow) {
            const auto caps = effectCapabilities();
            QString chosen;
            // VEYRA_EXP_PUSHFLOW_CRASH_ORDER=1 (read once): the non-experimental methods first, in the capability
            // model's order, then the experimental ones (engine::kPushCrashGuardOrder, tested in HardwareProfileTests.inc).
            static const bool modelOrder = [] { wchar_t v[4]{}; return GetEnvironmentVariableW(L"VEYRA_EXP_PUSHFLOW_CRASH_ORDER", v, 4) == 1 && v[0] == L'1'; }();
            QStringList order{QStringLiteral("vfg"), QStringLiteral("dlss"), QStringLiteral("fsr4"), QStringLiteral("fsr3"), QStringLiteral("xess"), QStringLiteral("anr"), QStringLiteral("amdfrc")};
            if (modelOrder) {
                order.clear();
                for (const auto method : engine::kPushCrashGuardOrder) order << fgEffectId(static_cast<engine::FrameGenerationBackend>(method));
            }
            for (const QString& name : order) {
                if (!caps.value(name).toMap().value("available").toBool()) continue;
                setFgBackendName(name);
                if (settings().frameGenerationBackend != engine::FrameGenerationBackend::PushFlow) { chosen = name; break; }
            }
            if (chosen.isEmpty()) setFgEnabled(false);
            veyra::log::warn("pushflow", std::format("PushFPS stopped inside PushFlow last time; switched to {}", chosen.isEmpty() ? std::string("frame generation off") : chosen.toStdString()));
            QTimer::singleShot(0, this, [this, chosen] {
                emit notice(chosen.isEmpty() ? tr("上次 PushFPS 在 PushFlow 运行时停止，已关闭补帧。请把日志发给我们")
                                             : tr("上次 PushFPS 在 PushFlow 运行时停止，已改用其他补帧方式。请把日志发给我们"), true);
            });
        }
    }
    impl_->sessionSaveTimer = new QTimer(this);
    impl_->sessionSaveTimer->setSingleShot(true);
    impl_->sessionSaveTimer->setInterval(300);
    const auto scheduleSave = [this] { impl_->sessionSaveTimer->start(); };
    connect(this, &QmlPlayerBridge::chainChanged, this, scheduleSave);
    connect(this, &QmlPlayerBridge::settingsChanged, this, scheduleSave);
    connect(impl_->sessionSaveTimer, &QTimer::timeout, this, [this] {
        if (!impl_->persistSession()) {
            veyra::log::error("ui-session", utf8Of(impl_->facade.error()).toStdString());
            emit notice(tr("当前修改尚未保存：") + uiText(impl_->facade.error()), true);
        }
    });
    // 60 Hz ceiling, and it does nothing at all when the snapshot is unchanged.
    impl_->hdrMemorySaveTimer=new QTimer(this);
    impl_->hdrMemorySaveTimer->setSingleShot(true);impl_->hdrMemorySaveTimer->setInterval(400);
    connect(impl_->hdrMemorySaveTimer,&QTimer::timeout,this,[this]{flushHdrMemory();});
    impl_->volumeSaveTimer=new QTimer(this);
    impl_->volumeSaveTimer->setSingleShot(true);impl_->volumeSaveTimer->setInterval(500);
    connect(impl_->volumeSaveTimer,&QTimer::timeout,this,[this]{
        if(impl_->savePrefs())veyra::log::info("ui-prefs",std::format("volume={:.3f} saved",impl_->prefs.value(QStringLiteral("volume")).toDouble()));
        else veyra::log::warn("ui-prefs","volume not saved");
    });
    impl_->timer = new QTimer(this);
    connect(impl_->timer, &QTimer::timeout, this, [this] {
        const bool had = impl_->haveSnapshot;
        const uint64_t before = impl_->publishedRevision;
        const bool wasRunning = impl_->snapshot.running;
        const bool wasImage = impl_->snapshot.image;
        const bool wasFailed = impl_->snapshot.failed;
        const bool wasResumePending = impl_->snapshot.deviceLossResumePending;
        const bool wasEngineHung = impl_->snapshot.status == engine::kEngineHangStatus;
        const bool wasFullscreenUnsafe = impl_->snapshot.vramFullscreenUnsafe;
        const auto wasTransport = impl_->snapshot.transport;
        const uint64_t wasSession = impl_->snapshot.sessionId;
        const auto oldSourceAspect=sourceAspect();
        if(impl_->poll()){emit settingsChanged();emitChainChanged();}
        pushFlowBudgetWatch();
        pushAutorunTick();   // PushFPS: test automation switches and [slipstream-config] (PushAutorun.cpp)
        if(wasSession!=impl_->snapshot.sessionId||oldSourceAspect!=sourceAspect())emit compareChanged();
        // Live recording state: the recorder owns the files, this side shows them.
        {
            const auto live=impl_->engine.recordingSnapshot();
            QVariantMap state;
            state["active"]=live.active;
            state["failed"]=live.failed;
            state["finishing"]=live.finishing;
            state["path"]=QString::fromStdWString(live.path);
            state["error"]=live.error.empty()?QString():uiText(live.error);
            state["note"]=live.note.empty()?QString():uiText(live.note);
            state["encoder"]=QString::fromStdWString(live.encoder);
            state["frames"]=QVariant::fromValue(qulonglong(live.frames));
            state["dropped"]=QVariant::fromValue(qulonglong(live.dropped));
            state["seconds"]=live.seconds;
            state["files"]=int(live.files);
            state["audio"]=live.audio;
            // PushFPS: counts finished files, so the interface can offer to edit the newest one.
            state["saved"]=QVariant::fromValue(qulonglong(live.saved));
            state["microphone"]=live.microphone;
            // PushFPS comparison clip: generated frames in it (0: both halves show the same).
            state["compare"]=live.compare;
            state["generatedFrames"]=QVariant::fromValue(qulonglong(live.generatedFrames));
            if(state!=impl_->recordingState){
                const auto previous=impl_->recordingState;
                impl_->recordingState=state;
                emit recordingChanged();
                // One notice per event: a failure, a finished file, a new file.
                const QString error=state.value("error").toString(),note=state.value("note").toString();
                if(live.failed&&!error.isEmpty()&&error!=previous.value("error").toString())emit notice(error,true);
                if(live.saved!=impl_->recordingSaved){
                    impl_->recordingSaved=live.saved;
                    if(live.compare&&live.generatedFrames==0)
                        emit notice(tr("对比片段里没有生成的帧，左右两边相同。请确认补帧正在运行"),true);
                    emit notice(note.isEmpty()?tr("录制已保存：%1").arg(state.value("path").toString())
                                              :tr("录制已保存：%1（%2）").arg(state.value("path").toString(),note),false);
                }else if(live.active&&!note.isEmpty()&&note!=previous.value("note").toString())emit notice(note,false);
            }
        }
        pollReplay();
        {
            // One notice per microphone failure, whichever recorder listens.
            const bool listening=impl_->recordingState.value("microphone").toBool()||impl_->replayState.value("microphone").toBool();
            const auto mic=listening?engine::microphoneStatus():engine::MicrophoneStatus{};
            const QString reason=listening&&!mic.open&&!mic.error.empty()?uiText(mic.error):QString();
            if(reason!=impl_->microphoneNotice){impl_->microphoneNotice=reason;if(!reason.isEmpty())emit notice(tr("麦克风：%1").arg(reason),true);}
        }
  // Custom: a display change re-applies that device's HDR curve. The id check is
  // a few Win32 calls, so this is safe on the polling path.
  syncHdrDisplayProfile();
  syncHdrTitleProfile();
        if (impl_->snapshot.vramRunawayMiB && (impl_->vramNoticeSession != impl_->snapshot.sessionId ||
            (!wasFullscreenUnsafe && impl_->snapshot.vramFullscreenUnsafe))) {
            impl_->vramNoticeSession = impl_->snapshot.sessionId;
            if (impl_->snapshot.vramFullscreenUnsafe)
                emit notice(tr("全屏期间显存持续增长了 %1 GB，已退出全屏保护播放；当前会话使用窗口播放。增强设置保留。"
                               "原因尚未确认，可开启设置中的 OBS 游戏采集兼容、重启后测试全屏。")
                                .arg(impl_->snapshot.vramRunawayMiB / 1024.0, 0, 'f', 1), true);
            else emit notice(tr("显存在设置未变时增加了 %1 GB，正在尝试回收；回收结果见诊断日志。原因尚未确认。")
                                 .arg(impl_->snapshot.vramRunawayMiB / 1024.0, 0, 'f', 1), true);
        }
        updateMaskOverlay();
        tickSubtitles();
        tickImageBatch();
        tickCapture();
        tickPs5();
        tickMoonlight();
        tickXbox();
        // Geometry uses the source DAR and the same transform as mouse/compare.
        if (impl_->snapshot.running && impl_->videoWindow) {
            const bool fresh = impl_->aspectSession != impl_->snapshot.sessionId;
            impl_->aspectSession = impl_->snapshot.sessionId;
            applyAspect(fresh);
        }
        {
            const auto& s = impl_->snapshot;
            if (impl_->resumeSession && s.sessionId == impl_->resumeSession && s.running && s.duration > 0) {
                const double at = impl_->resumeAt;
                impl_->resumeSession = 0;
                if (at >= 0.5 && at < s.duration - 0.5) {
                    seekTo(at);
                    veyra::log::info("ui-resume", std::format("resumed at {:.1f}s", at));
                    emit notice(tr("已从上次位置 %1 继续").arg(formatTime(at)), false);
                }
            }
            if (++impl_->positionTicks >= 120) {
                impl_->positionTicks = 0; rememberPosition(false);
                if(s.running&&!s.capture&&!s.image&&s.sourceWidth>=64&&s.sourceHeight>=64&&s.sourceWidth<=3840&&s.sourceHeight<=2160){
                    const QVariantMap extent{{"width",s.sourceWidth},{"height",s.sourceHeight}};
                    if(impl_->prefs.value(QStringLiteral("lastSourceExtent")).toMap()!=extent){
                        impl_->prefs[QStringLiteral("lastSourceExtent")]=extent;
                        if(!impl_->savePrefs())veyra::log::warn("ui-prefs","last source extent not saved");
                    }
                }
            }
        }
        // Status light: 1.4.4 sampled its dashboard history every 250 ms.
        if (++impl_->historyTicks >= 16) {
            impl_->historyTicks = 0;
            updateRunStatus();
        }
        // The renderer reopens on its own thread (device change, fallback); pick
        // up what it opened about twice a second.
        if (++impl_->audioPollTicks >= 30) {
            impl_->audioPollTicks = 0;
            const auto active = sink::activeRenderEndpoint();
            if (active.valid != impl_->audioActive.valid || active.id != impl_->audioActive.id ||
                active.fallback != impl_->audioActive.fallback || active.channels != impl_->audioActive.channels ||
                active.downmix != impl_->audioActive.downmix) {
                const bool fellBack = active.fallback && !impl_->audioActive.fallback;
                impl_->audioActive = active;
                emit audioDevicesChanged();
                if (fellBack) emit notice(tr("所选音频设备不可用，已切到系统默认设备"), true);
            }
        }
        if (!had || impl_->publishedRevision != before) {
            const auto& s = impl_->snapshot;
            if (!had || wasSession != s.sessionId || wasTransport != s.transport ||
                wasRunning != s.running || wasImage != s.image || wasFailed != s.failed)
                veyra::log::info("qml-window", std::format(
                    "source-state session={} transport={} running={} image={} failed={} opening={} revision={}",
                    s.sessionId, int(s.transport), s.running, s.image, s.failed,
                    impl_->openingSource, impl_->publishedRevision));
            impl_->power.update(s.running && !s.failed && !s.image && s.transport == engine::TransportState::Playing);
            if (had && !wasFailed && s.failed && !s.capture && !s.remotePlay &&
                impl_->prefString("decode") == QLatin1String("hardware"))
                emit notice(tr("已设为“强制硬解”，这个文件无法用硬件解码打开；可在 设置 → 播放 改回“自动”"), true);
            // A live source that fails says why, and the user is taken back to the
            // start page: the reason used to land only in the (closed) PS5 panel,
            // leaving a black cinema strip that looked like a minimised window.
            if (had && engine::pushLiveFailureShownNow(wasFailed, wasResumePending, s.failed, s.deviceLossResumePending) && (s.capture || s.remotePlay)) {
                const QString why = veyra::ui::i18n::text(s.status);
                veyra::log::warn("ui-live-failed", std::format("remote={} status={}", s.remotePlay, utf8Of(s.status).toStdString()));
                QString text = why.isEmpty() ? (s.remotePlay ? tr("PS5 串流没有连上") : tr("采集没有开始")) : why;
                // The interface itself may be gone with the device (Qt loses it too), so
                // the hint is also left for the next start.
                const QString injected = utf8Of(gfx::riskyInjections());
                if (const QString advice = injectionAdvice(injected); !advice.isEmpty()) {
                    text += QStringLiteral("；") + advice;
                    QFile marker(lastFailurePath());
                    if (marker.open(QIODevice::WriteOnly)) marker.write((QStringLiteral("device\n") + injected + QStringLiteral("\n")).toUtf8());
                }
                const auto now = std::chrono::steady_clock::now();
                const bool reconnect = s.gpuFailed && !s.remotePlay && impl_->liveKind == QLatin1String("capture") &&
                    (impl_->gpuReconnectLast == std::chrono::steady_clock::time_point{} || now - impl_->gpuReconnectLast > std::chrono::minutes(10));
                if (s.gpuFailed) veyra::log::warn("gpu-reconnect", std::format("session={} kind={} automatic={}", s.sessionId, impl_->liveKind.toStdString(), reconnect));
                if (reconnect) { impl_->gpuReconnectSession = s.sessionId; impl_->gpuReconnectDue = {}; text += QStringLiteral("；") + tr("将自动重新连接采集卡一次"); }
                emit notice(text, true);
                if (!reconnect && impl_->currentPage == QLatin1String("min")) emit navigate(QStringLiteral("home"));
            }
            // Engine watchdog (field logs(15)): a frozen picture says why, once.
            if (had && !wasEngineHung && s.status == engine::kEngineHangStatus) emit notice(uiText(s.status), true);
            // Network sources (#48): a recovered connection and now-and-then loss summaries.
            if (s.sessionId != impl_->netNoticeSession) {
                impl_->netNoticeSession = s.sessionId;
                impl_->netLossReported = 0;
                impl_->netReconnectsReported = 0;
                impl_->netLossNoticeAt = {};
            }
            if (s.network.active) {
                const auto now = std::chrono::steady_clock::now();
                if (s.network.reconnects > impl_->netReconnectsReported) {
                    impl_->netReconnectsReported = s.network.reconnects;
                    emit notice(tr("网络已重新连接，继续播放"), false);
                }
                const uint64_t lost = std::max(s.network.corruptPackets, s.network.corruptFrames);
                if (lost > impl_->netLossReported &&
                    (impl_->netLossNoticeAt == std::chrono::steady_clock::time_point{} ||
                     now - impl_->netLossNoticeAt >= std::chrono::seconds(20))) {
                    emit notice(tr("检测到网络丢包，已自动跳过 %1 处").arg(qulonglong(lost - impl_->netLossReported)), false);
                    impl_->netLossReported = lost;
                    impl_->netLossNoticeAt = now;
                }
            }
            emit snapshotChanged();
        }
        // The reconnect waits for the failed session's teardown (the GPU reset can hold it for
        // seconds) and is dropped if anything else was opened meanwhile.
        if (impl_->gpuReconnectSession) {
            const auto& s = impl_->snapshot;
            const auto now = std::chrono::steady_clock::now();
            if (s.sessionId != impl_->gpuReconnectSession || impl_->openingSource) {
                veyra::log::info("gpu-reconnect", "cancelled: another source was opened");
                impl_->gpuReconnectSession = 0;
            } else if (!s.running) {
                if (impl_->gpuReconnectDue == std::chrono::steady_clock::time_point{}) impl_->gpuReconnectDue = now + std::chrono::seconds(3);
                else if (now >= impl_->gpuReconnectDue) {
                    impl_->gpuReconnectSession = 0; impl_->gpuReconnectLast = now;
                    veyra::log::warn("gpu-reconnect", "reconnecting the capture card after the GPU failure");
                    emit notice(tr("GPU 已重置，正在自动重新连接采集卡"), false);
                    resumeCaptureSession();
                }
            }
        }
        // An export in flight needs its own poll; it is a separate job and its
        // snapshot is not part of the player snapshot.
        if (impl_->exportQueue.queue().needsTick()) pollExport();
        tickPlaylist();
        updateGameMode();
    });
    impl_->timer->start(16);
    startGpuSampler();
    // Overlays that hook presentation get injected into this process when a D3D device
    // appears (Qt's at start, the engine's at open); see gfx/PresentationHooks.h for what
    // they broke in the field. Log each once (every 2 s for two minutes, then every 10 s).
    auto* hookTimer = new QTimer(this);
    connect(hookTimer, &QTimer::timeout, this, [this, hookTimer, started = GetTickCount64()] {
        struct Seen { const wchar_t* module; const char* product; };
        static const Seen others[] = {
            {L"graphics-hook64.dll", "OBS game capture"}, {L"DiscordHook64.dll", "Discord overlay"},
            {L"gameoverlayrenderer64.dll", "Steam overlay"}, {L"nvspcap64.dll", "NVIDIA overlay / instant replay"},
            {L"ow-graphics-hook64.dll", "Overwolf overlay"},
        };
        static bool loggedOthers[std::size(others)]{};
        for (size_t k = 0; k < std::size(others); ++k)
            if (!loggedOthers[k] && GetModuleHandleW(others[k].module)) {
                loggedOthers[k] = true;
                veyra::log::info("overlay-hooks", std::format("{} is injected into this process", others[k].product));
            }
        // RivaTuner / GamePP are only logged. The XeSS guard that switched frame generation
        // away from XeSS while they were injected was removed on request (2026-10-02): the
        // interface now draws with Direct3D 12 like 1.4.4's process, which is what they
        // coexisted with.
        static bool handled = false;
        if (const auto* hook = gfx::injectedPresentationHook(); hook && !handled) {
            handled = true;
            veyra::log::warn("overlay-hooks", std::format("{} is injected into this process ({})",
                hook->product, QString::fromWCharArray(hook->module).toStdString()));
            if (GetModuleHandleW(L"RTSSHooks64.dll")) {
                wchar_t path[32768]{};
                GetModuleFileNameW(GetModuleHandleW(L"RTSSHooks64.dll"), path, DWORD(std::size(path)));
                veyra::log::info("overlay-hooks", std::format("RTSS hook module: activeServer={} path={}",
                    gfx::rivaTunerRunning(), QString::fromWCharArray(path).toStdString()));
            }
        }
        // RivaTuner arrived after a start with the interface on the GPU (it was not running
        // then, see main.cpp). Its OSD stays out of this process (RTSSHooksProfileOverride),
        // so nothing breaks; a restart moves the interface to software drawing and puts the
        // OSD on the video.
        static bool rivaTunerLate = false;
        if (!rivaTunerLate && !qApp->property("veyraSoftwareUi").toBool() && !qApp->property("veyraUiRendererForced").toBool()
                && GetModuleHandleW(L"RTSSHooks64.dll") && gfx::rivaTunerRunning()) {
            rivaTunerLate = true;
            const bool automatic = impl_->prefString("overlayCompat") != QLatin1String("off");
            veyra::log::warn("overlay-hooks", std::format("RivaTuner injected into a run with a GPU interface; its OSD is off in this process ({})",
                automatic ? "active OSD server: compatibility restart suggested" : "monitoring compatibility off"));
            if (automatic) emit overlayRestartSuggested(QStringLiteral("rtss"));
        }
        // NVIDIA's in-game overlay switched on after a start with the interface on the GPU
        // (main.cpp checks at start). Unlike RTSS it cannot be kept out of this process,
        // and with both swapchains hooked the video and interface threads deadlocked in
        // the field (gfx/PresentationHooks.h); a restart draws the interface in software.
        static bool nvidiaOverlayLate = false;
        if (!nvidiaOverlayLate && !qApp->property("veyraSoftwareUi").toBool() && !qApp->property("veyraUiRendererForced").toBool()
                && !GetEnvironmentVariableW(L"VEYRA_TEST_IGNORE_NVIDIA_OVERLAY", nullptr, 0) && gfx::nvidiaOverlayRunning()) {
            nvidiaOverlayLate = true;
            const bool automatic = impl_->prefString("overlayCompat") != QLatin1String("off");
            veyra::log::warn("overlay-hooks", std::format("NVIDIA overlay is on in a run with a GPU interface ({})",
                automatic ? "compatibility restart suggested" : "monitoring compatibility off"));
            if (automatic) emit overlayRestartSuggested(QStringLiteral("nvidia"));
        }
        // GamePP (游戏加加) started after Veyra or injected into it: same as NVIDIA's overlay.
        static bool gamePPLate = false;
        if (!gamePPLate && !qApp->property("veyraSoftwareUi").toBool() && !qApp->property("veyraUiRendererForced").toBool()
                && !GetEnvironmentVariableW(L"VEYRA_TEST_IGNORE_GAMEPP", nullptr, 0) && (gfx::gamePPInjected() || gfx::gamePPRunning())) {
            gamePPLate = true;
            const bool automatic = impl_->prefString("overlayCompat") != QLatin1String("off");
            veyra::log::warn("overlay-hooks", std::format("GamePP is running or injected in a run with a GPU interface ({})",
                automatic ? "compatibility restart suggested" : "monitoring compatibility off"));
            if (automatic) emit overlayRestartSuggested(QStringLiteral("gamepp"));
        }
        updateLiveCompanionCompat();
        // RivaTuner's default hooking keeps OBS game capture from hooking any Direct3D 12
        // program (2026-10-03, RTSS 7.3.5.28314 + OBS 32.1.2, a bare D3D12 window included;
        // RTSS version corrected against the executable on 2026-10-04); its
        // "Use Microsoft Detours API hooking" option lets both work. Said once, ever.
        static bool obsWithRivaTuner = false;
        if (!obsWithRivaTuner && GetModuleHandleW(L"graphics-hook64.dll") && GetModuleHandleW(L"RTSSHooks64.dll")) {
            obsWithRivaTuner = true;
            veyra::log::warn("overlay-hooks", "OBS game capture and RivaTuner are both injected: OBS may not get the picture unless RTSS uses Detours hooking for Veyra");
            if (!impl_->prefs.value(QStringLiteral("obsRivaTunerHintShown")).toBool()) {
                impl_->prefs[QStringLiteral("obsRivaTunerHintShown")] = true;
                (void)impl_->savePrefs();
                emit notice(tr("检测到 OBS 游戏采集和小飞机（RTSS）同时注入 PushFPS。两者默认的挂钩方式冲突，OBS 游戏采集可能抓不到画面（任何 D3D12 程序都一样）。"
                               "在 RTSS 里添加 PushFPS.exe，并在它的设置中勾选“Use Microsoft Detours API hooking”；或在 OBS 改用窗口采集（Windows 10 1903+）"), false);
            }
        }
        // Overlays inject when they decide the window is a game, e.g. on entering fullscreen
        // long after start; after the first two minutes look every 10 s instead of every 2 s.
        if (GetTickCount64() - started > 120000 && hookTimer->interval() < 10000) hookTimer->setInterval(10000);
    });
    hookTimer->start(2000);
    // The previous run crashed or lost the GPU with a known-risky component injected:
    // say so once the window is up (the crash handler cannot show anything itself).
    QTimer::singleShot(2500, this, [this] {
        QFile marker(lastFailurePath());
        if (!marker.exists()) return;
        QByteArray raw;
        if (marker.open(QIODevice::ReadOnly)) raw = marker.readAll();
        marker.close();
        marker.remove();
        // The crash handler writes UTF-16 (no allocation in the filter); the bridge UTF-8.
        const QString text = raw.size() > 1 && raw.at(1) == 0
            ? QString::fromUtf16(reinterpret_cast<const char16_t*>(raw.constData()), raw.size() / 2) : QString::fromUtf8(raw);
        const QStringList lines = text.split(QLatin1Char('\n'));
        const QString kind = lines.value(0), modules = lines.value(1);
        QString advice = injectionAdvice(kind + QLatin1Char(',') + modules);
        veyra::log::info("overlay-hooks", std::format("previous run: {} injected={}", kind.toStdString(), modules.toStdString()));
        if (advice.isEmpty()) return;
        const QString head = kind.startsWith(QStringLiteral("crash"))
            ? tr("上次 PushFPS 异常退出（崩溃在 %1）").arg(kind.mid(6).trimmed())
            : tr("上次采集时显卡设备丢失");
        emit notice(head + QStringLiteral("；") + advice, true);
    });
    // Unsupported saved FG choices were repaired together with both modes
    // above, using actual provider availability rather than a brand alone.
}

QmlPlayerBridge::~QmlPlayerBridge() {
    flushHdrMemory();
    if (qApp) qApp->removeEventFilter(this);
    if (qApp) qApp->removeNativeEventFilter(&impl_->displayChangeFilter);
    // rememberPosition(true) writes every preference, a pending volume included.
    if (impl_->volumeSaveTimer) impl_->volumeSaveTimer->stop();
    rememberPosition(true);
    if (impl_->sessionSaveTimer) impl_->sessionSaveTimer->stop();
    if (!impl_->persistSession())
        veyra::log::error("ui-session", utf8Of(impl_->facade.error()).toStdString());
}



} // namespace veyra::ui
