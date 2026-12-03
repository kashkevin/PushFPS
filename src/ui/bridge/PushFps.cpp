// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
//
// QML bridge: PushFPS features that only read engine numbers or reuse existing
// settings paths - the latency readout and "Optimise for my PC" measurements,
// game-preset HUD regions, and sharing clips (clipboard, Discord).
#include "../QmlPlayerBridge_p.h"
#include "veyra/engine/PushArchivePaths.h"
#include "veyra/engine/PushBenchmarkProbe.h"
#include "veyra/engine/PushCadence.h"
#include "veyra/engine/PushVideoOverlay.h"
#include "veyra/engine/PushDisplayPath.h"
#include "veyra/engine/PushOnScreenCadence.h"
#include "veyra/ui/PushInPictureCompose.h"
#include "veyra/engine/PushLegacyEnv.h"
#include <map>
#include <climits>
#include <algorithm>
#include "veyra/Brand.h"
#include "veyra/RuntimePaths.h"
#include "veyra/ngx/AnrProvider.h"
#include <chrono>
#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTemporaryDir>
#include <QClipboard>
#include <QDesktopServices>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHttpMultiPart>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMimeData>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QStandardPaths>
#include <QUrl>
#include <QFont>
#include <QFontMetrics>
#include <QImage>
#include <QPainter>
#include <QPen>
#include <QColor>
#include <QCoreApplication>
#include <QFontMetricsF>
#include <cstring>
#include <cmath>
#include <QTimer>
#include <QDateTime>
#include "veyra/gfx/D3D12DeviceContext.h"

namespace veyra::ui {
void pushSlipstreamLiveStats(QVariantMap& m);   // PushSlipstream.cpp: VEYRA_EXP_RP_GOVERNOR keys, none without it
namespace {
QVariant optionalNumber(const std::optional<double>& v) { return v && std::isfinite(*v) ? QVariant(*v) : QVariant(); }
// Discord's upload limit without server boosts or Nitro (2024 onwards).
constexpr qint64 kDiscordUploadLimit = 10ll * 1024 * 1024;
}

namespace {
// Stream "present" R1: the items' pictures (UI thread only), composed into one for the presenter (ui/PushInPictureCompose.h).
std::map<QString, InPictureLayer>& inPictureLayers() { static std::map<QString, InPictureLayer> layers; return layers; }
bool inPictureEnabled() { return !engine::pushLegacyRestored(engine::PushLegacyPart::VideoOverlay, engine::pushEnvironment()); }
int64_t steadyMs() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
}  // namespace

bool QmlPlayerBridge::pushSetVideoOverlay(const QString& key, const QVariant& image, double x, double y, double dpr) {
    if (!inPictureEnabled() || key.isEmpty() || key.size() > 32) return false;
    auto& layers = inPictureLayers();
    const QImage picture = image.canConvert<QImage>() ? image.value<QImage>() : QImage();
    // Bounded: a picture larger than 2048 x 2048 or placed far outside any window is no overlay item; it is refused.
    const bool usable = !picture.isNull() && picture.width() <= 2048 && picture.height() <= 2048 && std::isfinite(x) && std::isfinite(y) &&
                        std::abs(x) < 16384 && std::abs(y) < 16384;
    if (!usable) {
        if (layers.erase(key) == 0) return picture.isNull();   // nothing to take away: no new version
    } else {
        const double ratio = std::isfinite(dpr) && dpr > 0 && dpr < 8 ? dpr : 1.0;
        auto& layer = layers[key];
        layer.image = inPictureNormalized(picture);   // review S1: ratio 1, drawn pixel for pixel
        layer.x = int(std::lround(x * ratio));
        layer.y = int(std::lround(y * ratio));
    }
    const auto composed = inPictureCompose(layers);
    if (!layers.empty() && !composed) return false;
    const uint64_t version = engine::pushVideoOverlayBoard().publish(composed);
    if (usable) layers[key].version = version;
    return true;
}

QVariantMap QmlPlayerBridge::pushVideoOverlayState() const {
    QVariantMap drawn;
    const bool enabled = inPictureEnabled();
    const auto now = steadyMs();
    for (const auto& [name, layer] : inPictureLayers()) drawn.insert(name, enabled && engine::pushVideoOverlayBoard().drawnSince(layer.version, now));
    return {{"enabled", enabled}, {"drawn", drawn}};
}

QVariantMap QmlPlayerBridge::pushLiveStats() const {
    const auto& s = impl_->snapshot;
    const auto& flow = s.metrics.flow;
    const bool facadeApplying = impl_->facade.applying();
    QVariantMap m;
    m["running"] = s.running;
    m["capture"] = s.capture;
    m["failed"] = s.failed || s.gpuFailed;
    m["sessionId"] = QVariant::fromValue(qulonglong(s.sessionId));
    m["desiredRevision"] = QVariant::fromValue(qulonglong(s.desired.revision));
    m["appliedRevision"] = QVariant::fromValue(qulonglong(s.applied.revision));
    m["frameRevision"] = QVariant::fromValue(qulonglong(flow.latest.frame.settingsRevision));
    m["applying"] = facadeApplying || s.applying;
    // Frames are being produced with the settings the interface asked for.
    m["settled"] = s.running && !facadeApplying && !s.applying && s.desired.revision == s.applied.revision &&
                   flow.latest.frame.settingsRevision == s.applied.revision;
    m["submitFps"] = optionalNumber(s.submissionFps);
    // What reaches the screen and how evenly, INFERRED from our Present calls and the sync rule (engine::PushLiveCadence, published by the presenter once a
    // second). Not known with display sync Automatic, while the VRR state is unknown (evenness only), when
    // the XeSS SDK presents its own frames, or when nothing was presented in the last 3 s.
    {
        const auto live = engine::pushLiveCadenceBoard().read();
        const double nowMs = double(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()) / 1e6;
        const bool xessSdk = s.fgActive && s.applied.frameGenerationBackend == engine::FrameGenerationBackend::XeSS && flow.xessSdkSubmitFps > 0;
        const bool usable = s.running && !xessSdk && live.fresh(nowMs);
        m["shownFpsKnown"] = usable && live.shownKnown;
        m["shownFps"] = usable && live.shownKnown ? QVariant(live.shownFps) : QVariant();
        m["vrrActive"] = usable ? live.vrr : -1;
        m["unevenKnown"] = usable && live.unevenKnown;
        m["unevenPct"] = usable && live.unevenKnown ? QVariant(live.unevenPct) : QVariant();
        m["uneven"] = usable && live.uneven();
    }
    m["submitLowFps"] = optionalNumber(s.submissionLow1Fps);
    m["sourceFps"] = s.fps;
    m["contentFps"] = s.contentFps;
    m["captureFps"] = s.captureFps;
    m["captureReceived"] = QVariant::fromValue(qulonglong(s.captureReceived));
    m["captureDropped"] = QVariant::fromValue(qulonglong(s.captureDropped));
    m["latencyMs"] = optionalNumber(flow.softwareLatencyMs);
    m["latencyP95Ms"] = optionalNumber(flow.softwareLatencyP95Ms);
    m["latencySamples"] = QVariant::fromValue(qulonglong(flow.latencySamples));
    // Package 15 (engine/PushDelaySplit.h): latencyMs = picture + first generated frame + wait + margin, same frames.
    m["latencyPictureMs"] = optionalNumber(flow.latencyPictureMs);
    m["latencyFirstGeneratedMs"] = optionalNumber(flow.latencyFirstGeneratedMs);
    m["latencyWaitMs"] = optionalNumber(flow.latencyWaitMs);
    m["latencyMarginMs"] = optionalNumber(flow.latencyMarginMs);
    m["latencySplitShare"] = flow.latencySplitShare;
    // Stream "s10-display" (engine/PushDisplayPath.h): Present call -> the vblank that showed it, the last second (DXGI frame
    // statistics; software timers, not photons). Its own figure: never added into latencyMs.
    {
        const double toScreenNowMs = double(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
        const auto toScreen = engine::pushToScreenBoard().read(toScreenNowMs);
        // VEYRA_TEST_RP_LEGACY_PACKAGE15 / _DISPLAY_UI and _GSYNC_RESTART (PushLegacy.h): the interface additions as in Package 15.
        static const bool displayUi = !engine::pushLegacyRestored(engine::PushLegacyPart::DisplayUi, engine::pushEnvironment());
        static const bool gsyncRestartRow = !engine::pushLegacyRestored(engine::PushLegacyPart::GsyncRestart, engine::pushEnvironment());
        m["gsyncRestartRow"] = gsyncRestartRow;
        const bool toScreenKnown = displayUi && s.running && toScreen.known;
        m["toScreenKnown"] = toScreenKnown;
        m["toScreenP50Ms"] = toScreenKnown ? QVariant(toScreen.p50Ms) : QVariant();
        m["toScreenP95Ms"] = toScreenKnown ? QVariant(toScreen.p95Ms) : QVariant();
        m["toScreenCoversMonitor"] = toScreen.coversMonitor;
        m["toScreenWindowedHwComposition"] = toScreen.windowedHw;
    }
    // Stream "s12-pace" (engine/PushOnScreenCadence.h, [cadence]): the last 10 s window. onScreenPath 0 composed: at least
    // onScreenEvenPctMin..Max % of frames were held exactly the expected refreshes (DXGI frame statistics, not photons); 1 the driver
    // reports direct display, 2 the refresh count stood still: then only the Present spacing is known (onScreenSpacingEvenPct),
    // a measure BEFORE the screen (review 1 MUST 3: never shown under the same words as the composed figure).
    {
        const double nowMs = double(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
        const auto on = engine::pushOnScreenBoard().read(nowMs);
        const bool known = s.running && on.known;
        m["onScreenKnown"] = known;
        m["onScreenPath"] = known ? on.path : -1;
        m["onScreenRefreshes"] = known ? on.expectedRefreshes : 0;
        // Review 2 MUST 1: both bounds of the composed path's even share; onScreenNarrow when they are at most 10 points apart.
        m["onScreenEvenPctMin"] = known && on.evenPctMin >= 0 ? QVariant(on.evenPctMin) : QVariant();
        m["onScreenEvenPctMax"] = known && on.evenPctMax >= 0 ? QVariant(on.evenPctMax) : QVariant();
        m["onScreenNarrow"] = known && on.narrow;
        m["onScreenSpacingEvenPct"] = known && on.spacingEvenPct >= 0 ? QVariant(on.spacingEvenPct) : QVariant();
        m["onScreenDirectSeen"] = on.directSeen;
    }
    m["fgActive"] = s.fgActive;
    // The multiplier the last pair used (adaptive mode, output cap or a reduced group).
    m["fgMultiplierNow"] = s.previewFgMultiplier;
    // Frame Pacing Repair: kept frames seen and re-timed since the source opened.
    m["pacingFrames"] = QVariant::fromValue(qulonglong(s.pacingFrames));
    m["hudLockState"] = s.hudLockState;
    m["hudGuardState"] = s.hudGuardState;
    // Stream "s13-hud" review 1: what the hints under Live HUD Lock follow (the order in force, the soft-edge rule as
    // applied, whether the generator's input was pre-cleaned in the newest pair, the pre-clean restricted to the centre).
    m["hudFastPath"] = s.hudFastPath;
    m["hudMark"] = s.hudMark;
    // Review 1 S7 (stream "s14-xhair"): what the soft-edge rule does while its preference is unset (on; off under
    // VEYRA_TEST_RP_LEGACY_HUD_MARK_DEFAULT or _PACKAGE18, as Preferences.cpp applies it), so its row shows what runs.
    static const bool hudMarkDefault = !engine::pushLegacyRestored(engine::PushLegacyPart::HudMarkDefault19, engine::pushEnvironment());
    m["hudMarkDefault"] = hudMarkDefault;
    m["hudPreCleaned"] = s.hudPreCleaned;
    m["hudCentreOnly"] = s.hudCentreOnly;
    m["pushFlowPrecision"] = QString::fromStdString(s.pushFlowPrecision);
    m["pushFlowRebuild"] = s.pushFlowRebuild;
    m["pushFlowP50Ms"] = s.pushFlowP50Ms;
    m["pushFlowP95Ms"] = s.pushFlowP95Ms;
    m["pacingRepaired"] = QVariant::fromValue(qulonglong(s.pacingRepaired));
    m["srActive"] = s.srActive;
    m["nrActive"] = s.nrActive;
    m["fgBudgetLimited"] = s.fgBudgetLimited;
    m["backendWarning"] = QString::fromStdWString(s.backendWarning);
    m["displayRefreshHz"] = impl_->displayRefreshHz;
    m["gpuUtilization"] = gpuUtilizationKnown() ? QVariant(gpuUtilization()) : QVariant();
    m["sourceWidth"] = int(s.sourceWidth);
    m["sourceHeight"] = int(s.sourceHeight);
    m["outputWidth"] = int(s.metrics.resolution.output.width);
    m["outputHeight"] = int(s.metrics.resolution.output.height);
    m["hdr"] = s.sourceHdr;
    // Statistics overlay (PushStatsOverlay.qml) and the performance modes: numbers the engine already has,
    // copied as they are. A key that is absent or null means "not measured" and is shown as that.
    m["realPresentFps"] = flow.realPresentFps;
    m["generatedPresentFps"] = flow.generatedPresentFps;
    m["remotePlay"] = s.remotePlay;
    if (s.remotePlay && s.remoteRatesReady) {
        m["streamReceivedFps"] = s.remoteReceivedFps;
        m["streamDecodedFps"] = s.remoteDecodedFps;
    }
    // VEYRA_EXP_RP_STREAM_DEDUP: what the console sends and how many of those pictures are new, per 10 s.
    const auto& cadence = s.streamCadence;
    m["cadenceActive"] = cadence.active;
    if (cadence.active) {
        m["cadenceState"] = cadence.state;
        m["cadenceStreamFps"] = cadence.streamFps;
        m["cadenceSourceFps"] = cadence.sourceFps;
        m["cadenceRealPresentedFps"] = cadence.realPresentedFps;
        m["cadenceGeneratedPresentedFps"] = cadence.generatedPresentedFps;
        m["cadencePresentedFps"] = cadence.presentedFps;
    }
    // VEYRA_EXP_RP_HEALTH: the newest five-second connection health snapshot. No addresses.
    const auto& health = s.remoteHealth;
    m["healthValid"] = s.remotePlay && health.valid;
    if (s.remotePlay && health.valid) {
        m["healthGrade"] = QString::fromLatin1(remoteplay::healthGradeName(health.grade));
        m["healthLossPercent"] = health.counterWrap ? QVariant() : QVariant(health.lossPercent);   // a wrapped counter: unknown, never "-1.00 %"
        m["healthJitterMs"] = health.frameJitterMs;
        m["healthJitterPeakMs"] = health.frameJitterPeakMs;
        m["healthRecoveryEvents"] = QVariant::fromValue(qulonglong(health.recoveryEvents()));
        m["healthFrameDrops"] = QVariant::fromValue(qulonglong(health.networkFrameDrops));
        m["healthRttMs"] = optionalNumber(health.rttMs);
        m["routeKnown"] = health.route.addressKnown;
        m["routeDirectLan"] = health.route.directLan();
        m["routeLink"] = QString::fromLatin1(health.route.linkName());
    }
    // VEYRA_EXP_RP_STATS=1: the newest [slipstream-net] window (NetDiagnostics.h) for the Network
    // Diagnostics panel, and the dominant cause again with the engine's own evidence added. Absent keys
    // and nulls are "not available"; nothing here is estimated. No addresses or names.
    const auto& net = s.remoteNet;
    m["netValid"] = s.remotePlay && net.valid;
    if (s.remotePlay && net.valid) {
        const auto count = [](const std::optional<std::uint64_t>& v) { return v ? QVariant::fromValue(qulonglong(*v)) : QVariant(); };
        const auto positive = [](double v) { return v >= 0 && std::isfinite(v) ? QVariant(v) : QVariant(); };
        m["netSeconds"] = net.health.seconds;
        m["netCodec"] = QString::fromStdString(net.codec);
        m["netWidth"] = int(net.width);
        m["netHeight"] = int(net.height);
        m["netResolutionChanges"] = QVariant::fromValue(qulonglong(net.resolutionChanges));
        m["netFps"] = net.health.receivedFps;
        m["netRequestedKbps"] = net.requestedKbps;
        m["netKbps"] = net.kbps;
        m["netKbpsMin1s"] = optionalNumber(net.kbpsMin1s);
        m["netKbpsMax1s"] = optionalNumber(net.kbpsMax1s);
        m["netConsoleTargetKbps"] = positive(net.health.console.targetKbps);
        m["netPackets"] = QVariant::fromValue(qulonglong(net.health.packetsReceived + net.health.packetsLost));
        // A wrapped library loss counter (counterWrap): the loss figures of this window are unavailable.
        m["netCounterWrap"] = net.counterWrap;
        m["netLossPercent"] = net.counterWrap ? QVariant() : QVariant(net.health.lossPercent);
        m["netMissing"] = net.counterWrap ? QVariant() : QVariant::fromValue(qulonglong(net.missing));
        m["netLate"] = QVariant::fromValue(qulonglong(net.late));
        m["netMissingNotLate"] = net.counterWrap ? QVariant() : QVariant::fromValue(qulonglong(net.missingNotLate));
        m["netReordered"] = QVariant::fromValue(qulonglong(net.health.reordered));
        m["netDropOther"] = QVariant::fromValue(qulonglong(net.dropOther));
        m["netFecRecovered"] = QVariant::fromValue(qulonglong(net.health.fecRecovered));
        m["netFecFailed"] = QVariant::fromValue(qulonglong(net.health.fecFailed));
        m["netFecRecoveryPct"] = optionalNumber(net.fecRecoveryPct);
        m["netFramesLost"] = QVariant::fromValue(qulonglong(net.framesLost));
        m["netRecoveries"] = QVariant::fromValue(qulonglong(net.health.decoderResets));
        m["netIngressDropped"] = QVariant::fromValue(qulonglong(net.ingressDropped));
        m["netJitterMs"] = net.health.frameJitterMs;
        m["netJitterPeakMs"] = net.health.frameJitterPeakMs;
        m["netToDecodeP95Ms"] = optionalNumber(net.netToDecodeP95Ms);
        m["netUdpInErrors"] = count(net.udpInErrors);
        m["netNicDiscards"] = count(net.nicDiscards);
        m["netRoute"] = QString::fromLatin1(remoteplay::routeHopName(net.hop));
        m["netRouteClass"] = QString::fromLatin1(remoteplay::routeClassName(net.health.route));
        remoteplay::EngineEvidence engineEvidence;
        engineEvidence.valid = true;
        if (gpuUtilizationKnown()) engineEvidence.gpuUtilizationPct = double(gpuUtilization());
        engineEvidence.fgActive = s.fgActive;
        engineEvidence.fgBudgetLimited = s.fgBudgetLimited;
        engineEvidence.enhancementActive = s.srActive || s.nrActive;
        if (flow.realPresentFps > 0) engineEvidence.realPresentFps = flow.realPresentFps;
        if (s.remoteRatesReady) engineEvidence.decodedFps = s.remoteDecodedFps;
        const auto verdict = remoteplay::classifyStream(net.evidence, engineEvidence);
        m["netBottleneck"] = QString::fromLatin1(remoteplay::streamCauseName(verdict.cause));
        m["netSigns"] = QString::fromStdString(remoteplay::formatStreamCauseSigns(verdict.signs));
        m["netEvidence"] = QString::fromStdString(verdict.evidence);
    }
    pushSlipstreamLiveStats(m);
    return m;
}

void QmlPlayerBridge::pushBenchmarkBegin() { engine::pushBenchmarkProbe().begin(); }

QVariantMap QmlPlayerBridge::pushBenchmarkEnd() {
    const auto r = engine::pushBenchmarkProbe().end();
    veyra::log::info("push-benchmark", std::format("window valid={} seconds={:.2f} fps={:.2f} low1={:.2f} low01={:.2f} jitterMs={:.3f} "
        "presents={} generated={} gaps={} latencyMean={:.2f} p50={:.2f} p95={:.2f} samples={}",
        r.valid, r.seconds, r.fps, r.low1Fps, r.low01Fps, r.intervalStdMs, r.presents, r.generatedPresents, r.gaps,
        r.latencyMeanMs, r.latencyP50Ms, r.latencyP95Ms, r.latencySamples));
    return {{"valid", r.valid}, {"seconds", r.seconds}, {"fps", r.fps}, {"low1Fps", r.low1Fps}, {"low01Fps", r.low01Fps},
            {"jitterMs", r.intervalStdMs}, {"presents", QVariant::fromValue(qulonglong(r.presents))},
            {"generatedPresents", QVariant::fromValue(qulonglong(r.generatedPresents))},
            {"realPresents", QVariant::fromValue(qulonglong(r.realPresents))}, {"gaps", QVariant::fromValue(qulonglong(r.gaps))},
            {"latencyMeanMs", r.latencyMeanMs}, {"latencyP50Ms", r.latencyP50Ms}, {"latencyP95Ms", r.latencyP95Ms},
            {"latencySamples", QVariant::fromValue(qulonglong(r.latencySamples))}};
}

bool QmlPlayerBridge::pushSetExclusionRegions(const QVariantList& regions, double feather) {
    std::array<engine::ProtectionRect, 4> rects{};
    size_t count = 0;
    for (const auto& item : regions) {
        if (count >= rects.size()) break;
        const auto r = item.toMap();
        const auto num = [&](const char* key) {
            const double v = r.value(key).toDouble();
            return float(std::isfinite(v) ? std::clamp(v, 0.0, 1.0) : 0.0);
        };
        engine::ProtectionRect q{std::min(num("left"), num("right")), std::min(num("top"), num("bottom")),
                                 std::max(num("left"), num("right")), std::max(num("top"), num("bottom")), r.value("ellipse").toBool()};
        if (q.right - q.left < 0.005f || q.bottom - q.top < 0.005f) continue;
        rects[count++] = q;
    }
    const float px = float(std::isfinite(feather) ? std::clamp(feather, 0.0, 64.0) : 8.0);
    if (count == 0 && !impl_->chain.firstOf(engine::EffectType::Exclusion)) return true;  // nothing to turn off
    const bool ok = editProtection([&](engine::ChainNode& node) {
        node.protection.regions = rects;
        node.protection.featherPixels = px;
        node.protection.enabled = count > 0;
        node.enabled = count > 0;
        return true;
    }, true);
    veyra::log::info("push-presets", std::format("exclusion regions={} feather={:.1f} accepted={}", count, px, ok));
    return ok;
}

bool QmlPlayerBridge::pushCopyText(const QString& text) {
    auto* clipboard = QGuiApplication::clipboard();
    if (!clipboard || text.size() > 1 << 20) return false;
    clipboard->setText(text);
    return true;
}

bool QmlPlayerBridge::pushCopyFile(const QString& path) {
    const QFileInfo info(path);
    auto* clipboard = QGuiApplication::clipboard();
    if (!clipboard || !info.isFile()) { emit notice(tr("文件不存在：%1").arg(path), true); return false; }
    auto* data = new QMimeData;
    data->setUrls({QUrl::fromLocalFile(info.absoluteFilePath())});
    clipboard->setMimeData(data);  // the clipboard owns it
    return true;
}

bool QmlPlayerBridge::pushOpenDiscord() {
    if (QDesktopServices::openUrl(QUrl(QStringLiteral("discord://-/channels/@me")))) return true;
    return QDesktopServices::openUrl(QUrl(QStringLiteral("https://discord.com/app")));
}

bool QmlPlayerBridge::pushShareToDiscord(const QString& path) {
    const QString webhook = impl_->prefString("pushDiscordWebhook").trimmed();
    const QFileInfo info(path);
    if (webhook.isEmpty()) { emit pushShareFinished(false, tr("请先在 设置 → 播放 中填写 Discord Webhook 地址")); return false; }
    if (!info.isFile()) { emit pushShareFinished(false, tr("文件不存在：%1").arg(path)); return false; }
    if (info.size() > kDiscordUploadLimit) {
        emit pushShareFinished(false, tr("片段有 %1 MB，Discord 默认只接收 10 MB 以内的文件。已复制到剪贴板，可在 Discord 中粘贴（会提示压缩或使用 Nitro）")
                                       .arg(double(info.size()) / (1024.0 * 1024.0), 0, 'f', 1));
        pushCopyFile(path);
        return false;
    }
    auto* file = new QFile(info.absoluteFilePath());
    if (!file->open(QIODevice::ReadOnly)) { delete file; emit pushShareFinished(false, tr("无法读取文件：%1").arg(path)); return false; }
    auto* multi = new QHttpMultiPart(QHttpMultiPart::FormDataType);
    QHttpPart payload;
    payload.setHeader(QNetworkRequest::ContentDispositionHeader, QStringLiteral("form-data; name=\"payload_json\""));
    payload.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
    payload.setBody(QJsonDocument(QJsonObject{{"content", QStringLiteral("%1 · %2").arg(QString::fromLatin1(brand::kProductName), info.completeBaseName())}})
                        .toJson(QJsonDocument::Compact));
    multi->append(payload);
    QHttpPart part;
    part.setHeader(QNetworkRequest::ContentDispositionHeader,
                   QStringLiteral("form-data; name=\"files[0]\"; filename=\"%1\"").arg(info.fileName().replace(QLatin1Char('"'), QLatin1Char('_'))));
    part.setHeader(QNetworkRequest::ContentTypeHeader, info.suffix().compare(QStringLiteral("mkv"), Qt::CaseInsensitive) == 0
                       ? QStringLiteral("video/x-matroska") : QStringLiteral("video/mp4"));
    part.setBodyDevice(file);
    file->setParent(multi);
    multi->append(part);
    auto* network = findChild<QNetworkAccessManager*>(QStringLiteral("pushfps-share"));
    if (!network) { network = new QNetworkAccessManager(this); network->setObjectName(QStringLiteral("pushfps-share")); }
    QNetworkRequest request{QUrl(webhook)};
    request.setTransferTimeout(120000);
    auto* reply = network->post(request, multi);
    multi->setParent(reply);
    const QString name = info.fileName();
    connect(reply, &QNetworkReply::finished, this, [this, reply, name] {
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const bool ok = reply->error() == QNetworkReply::NoError && status >= 200 && status < 300;
        veyra::log::info("push-share", std::format("discord webhook status={} error={}", status, int(reply->error())));
        if (ok) emit pushShareFinished(true, tr("已发送到 Discord：%1").arg(name));
        else if (status == 413) emit pushShareFinished(false, tr("Discord 拒绝了文件：太大"));
        else if (status == 401 || status == 404) emit pushShareFinished(false, tr("Discord Webhook 地址无效或已被删除"));
        else emit pushShareFinished(false, tr("发送到 Discord 失败（%1）").arg(status ? QString::number(status) : reply->errorString()));
        reply->deleteLater();
    });
    return true;
}

QString QmlPlayerBridge::pushImportTextFile(const QString& title) {
    const QString path = QFileDialog::getOpenFileName(nullptr, title, QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation),
                                                      tr("PushFPS 游戏预设 (*.pushfps);;所有文件 (*)"));
    if (path.isEmpty()) return {};
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly) || file.size() > 256 * 1024) { emit notice(tr("无法读取文件：%1").arg(path), true); return {}; }
    return QString::fromUtf8(file.readAll());
}

bool QmlPlayerBridge::pushExportTextFile(const QString& title, const QString& suggestedName, const QString& text) {
    QString base = suggestedName;
    for (const QChar c : QStringLiteral("\\/:*?\"<>|")) base.replace(c, QLatin1Char('_'));
    const QString path = QFileDialog::getSaveFileName(nullptr, title,
        QDir(QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation)).filePath(base + QStringLiteral(".pushfps")),
        tr("PushFPS 游戏预设 (*.pushfps)"));
    if (path.isEmpty()) return false;
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate) || file.write(text.toUtf8()) < 0) {
        emit notice(tr("无法保存文件：%1").arg(path), true);
        return false;
    }
    emit notice(tr("已保存：%1").arg(QDir::toNativeSeparators(path)), false);
    return true;
}

// --- Apex Neural Rendering (ANR) ------------------------------------------------
namespace {
QString anrDirectory() { return QString::fromStdWString(ngx::AnrProvider::directory(runtime::localRuntimeDirectory().wstring())); }
// The folder of the package that holds ANR's frame generation DLL (Apex ships it as
// "...\Apex Neural Rendering FG\dlssg\nvngx_dlssg.dll"; the DLL's folder is self-contained).
QString findAnrDll(const QString& root) {
    QDirIterator it(root, {QStringLiteral("nvngx_dlssg.dll")}, QDir::Files, QDirIterator::Subdirectories);
    QString best;
    while (it.hasNext()) {
        const QString path = it.next();
        // Prefer ANR's own copy over any other nvngx_dlssg.dll a package might carry.
        if (best.isEmpty() || path.contains(QStringLiteral("Apex"), Qt::CaseInsensitive)) best = path;
    }
    return best;
}
// Copies a folder tree for the ANR add-on: links are never followed, programs and scripts are left
// out (engine/PushArchivePaths.h), and the file count and size are capped.
bool copyTree(const QString& from, const QString& to, int& files, int& skipped, qint64& bytes) {
    QDir source(from);
    if (!QDir().mkpath(to)) return false;
    for (const QFileInfo& info : source.entryInfoList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot | QDir::System | QDir::Hidden)) {
        if (info.isSymLink() || info.isJunction() || !engine::archive::safeEntry(info.fileName().toStdString())) { ++skipped; continue; }
        const QString target = QDir(to).filePath(info.fileName());
        if (info.isDir()) { if (!copyTree(info.filePath(), target, files, skipped, bytes)) return false; continue; }
        if (!info.isFile() || !engine::archive::copiedType(info.fileName().toStdString())) { ++skipped; continue; }
        bytes += info.size();
        if (++files > engine::archive::kMaxFiles || bytes > engine::archive::kMaxBytes) return false;
        QFile::remove(target);
        if (!QFile::copy(info.filePath(), target)) return false;
    }
    return true;
}
QString sha256Of(const QString& path) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return {};
    QCryptographicHash h(QCryptographicHash::Sha256);
    if (!h.addData(&f)) return {};
    return QString::fromLatin1(h.result().toHex());
}
}

QVariantMap QmlPlayerBridge::pushAnrState() const {
    const QString dir = anrDirectory();
    return {{"installed", ngx::AnrProvider::available(runtime::localRuntimeDirectory().wstring())},
            {"folder", QDir::toNativeSeparators(dir)}, {"name", QString::fromLatin1(brand::kAnrName)},
            {"maker", QString::fromLatin1(brand::kAnrMaker)}, {"url", QString::fromLatin1(brand::kAnrUrl)}};
}

bool QmlPlayerBridge::pushInstallAnr() {
    const QString picked = QFileDialog::getOpenFileName(nullptr, tr("选择从 Apex Compute 下载的 ANR 压缩包"),
        QStandardPaths::writableLocation(QStandardPaths::DownloadLocation),
        tr("ANR 安装包 (*.zip nvngx_dlssg.dll);;所有文件 (*)"));
    if (picked.isEmpty()) return false;
    QTemporaryDir staging;
    QString root = QFileInfo(picked).absolutePath();
    if (picked.endsWith(QStringLiteral(".zip"), Qt::CaseInsensitive)) {
        if (!staging.isValid()) { emit notice(tr("无法创建临时文件夹"), true); return false; }
        const QString tar = QDir(QProcessEnvironment::systemEnvironment().value(QStringLiteral("SystemRoot"), QStringLiteral("C:/Windows")))
                                .filePath(QStringLiteral("System32/tar.exe"));
        // Look at every entry first: nothing that would land outside the staging folder is extracted.
        QProcess list;
        list.start(tar, {QStringLiteral("-tf"), picked});
        if (!list.waitForFinished(60000) || list.exitStatus() != QProcess::NormalExit || list.exitCode() != 0) {
            emit notice(tr("无法解压 ANR 压缩包：%1").arg(QFileInfo(picked).fileName()), true);
            return false;
        }
        const QStringList entries = QString::fromUtf8(list.readAllStandardOutput()).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        if (entries.isEmpty() || entries.size() > engine::archive::kMaxFiles * 2) {
            emit notice(tr("ANR 压缩包的内容不对，已停止安装"), true);
            return false;
        }
        for (const QString& raw : entries) {
            const QString entry = raw.trimmed();
            if (!engine::archive::safeEntry(entry.toStdString())) {
                veyra::log::warn("anr-install", std::format("refused archive entry: {}", entry.toStdString()));
                emit notice(tr("ANR 压缩包里有指向安装文件夹以外的路径，为了安全已停止安装"), true);
                return false;
            }
        }
        QProcess unzip;
        unzip.start(tar, {QStringLiteral("-xf"), picked, QStringLiteral("-C"), staging.path()});
        if (!unzip.waitForFinished(120000) || unzip.exitStatus() != QProcess::NormalExit || unzip.exitCode() != 0) {
            emit notice(tr("无法解压 ANR 压缩包：%1").arg(QFileInfo(picked).fileName()), true);
            return false;
        }
        root = staging.path();
    }
    const QString dll = findAnrDll(root);
    if (dll.isEmpty()) { emit notice(tr("这个文件里没有 ANR 的 nvngx_dlssg.dll，请选择 Apex 的 anr-fg 安装包"), true); return false; }
    // Install into a new folder next to the old one, then swap: a failed copy leaves the previous
    // installation as it was.
    const QString target = anrDirectory();
    const QString fresh = target + QStringLiteral(".new"), previous = target + QStringLiteral(".old");
    QDir(fresh).removeRecursively();
    QDir(previous).removeRecursively();
    int files = 0, skipped = 0;
    qint64 bytes = 0;
    if (!copyTree(QFileInfo(dll).absolutePath(), fresh, files, skipped, bytes) || !QFileInfo::exists(QDir(fresh).filePath(QStringLiteral("nvngx_dlssg.dll")))) {
        QDir(fresh).removeRecursively();
        emit notice(tr("无法复制 ANR 文件到 %1").arg(QDir::toNativeSeparators(target)), true);
        return false;
    }
    const bool hadOld = QFileInfo::exists(target);
    if (hadOld && !QDir().rename(target, previous)) {
        QDir(fresh).removeRecursively();
        emit notice(tr("ANR 文件正在使用中，请关闭画面后再安装"), true);
        return false;
    }
    if (!QDir().rename(fresh, target)) {
        if (hadOld) QDir().rename(previous, target);
        QDir(fresh).removeRecursively();
        emit notice(tr("无法复制 ANR 文件到 %1").arg(QDir::toNativeSeparators(target)), true);
        return false;
    }
    QDir(previous).removeRecursively();
    // What was installed, for the log and the user (ANR has no published checksums to compare with).
    const QString hash = sha256Of(QDir(target).filePath(QStringLiteral("nvngx_dlssg.dll")));
    veyra::log::info("anr-install", std::format("installed files={} skipped={} bytes={} nvngx_dlssg.dll sha256={} from={}",
                                                files, skipped, bytes, hash.toStdString(), QFileInfo(picked).fileName().toStdString()));
    refreshComponentList();
    emit notice(tr("ANR 已安装（%1 个文件）。重新启动 PushFPS 后，可在补帧方式中选择 ANR").arg(files)
                + (skipped > 0 ? tr("；没有复制 %1 个程序或脚本文件").arg(skipped) : QString())
                + QStringLiteral(" · SHA-256 ") + hash.left(16), false);
    return true;
}

bool QmlPlayerBridge::pushOpenAnrFolder() {
    const QString dir = anrDirectory();
    QDir().mkpath(dir);
    return QDesktopServices::openUrl(QUrl::fromLocalFile(dir));
}

QString QmlPlayerBridge::pushLinkUrl(const QString& key) const {
    if (key == QLatin1String("repo")) return QString::fromLatin1(brand::kRepositoryUrl);
    if (key == QLatin1String("veyra")) return QString::fromLatin1(brand::kUpstreamUrl);
    if (key == QLatin1String("anr")) return QString::fromLatin1(brand::kAnrUrl);
    if (key == QLatin1String("rife")) return QString::fromLatin1(brand::kRifeUrl);
    if (key == QLatin1String("anrReleases")) return QString::fromLatin1(brand::kAnrReleasesUrl);
    if (key == QLatin1String("apex")) return QString::fromLatin1(brand::kApexUrl);
    if (key == QLatin1String("creator")) return QString::fromLatin1(brand::kCreatorUrl);
    if (key == QLatin1String("frameInputDocs")) return QString::fromLatin1(brand::kRepositoryUrl) + QStringLiteral("/blob/main/docs/FRAME-INPUT-API.md");
    return {};
}

bool QmlPlayerBridge::pushOpenLink(const QString& key) {
    const QString url = pushLinkUrl(key);
    return !url.isEmpty() && QDesktopServices::openUrl(QUrl(url));
}


// --- PushFPS automatic HUD detection ------------------------------------------
bool QmlPlayerBridge::pushStartHudDetection(int samples) {
    if (!hasSource()) { emit notice(tr("没有正在播放的画面，无法识别 HUD"), true); return false; }
    impl_->engine.startHudDetection(uint32_t(std::clamp(samples, 1, 32)), 350);
    return true;
}

void QmlPlayerBridge::pushCancelHudDetection() { impl_->engine.cancelHudDetection(); }

QVariantMap QmlPlayerBridge::pushHudDetection() {
    const auto st = impl_->engine.hudDetection();
    QVariantMap m;
    m["running"] = st.running;
    m["done"] = st.done;
    m["failed"] = st.failed;
    m["taken"] = int(st.taken);
    m["target"] = int(st.target);
    m["error"] = st.error.empty() ? QString() : uiText(st.error);
    m["tooStill"] = st.detection.tooStill;
    m["motion"] = st.detection.motion;
    m["revision"] = QVariant::fromValue(qulonglong(st.revision));
    QVariantList regions;
    for (const auto& r : st.detection.regions)
        regions << QVariantMap{{"left", r.left}, {"top", r.top}, {"right", r.right}, {"bottom", r.bottom}, {"ellipse", false}};
    m["regions"] = regions;
    // The last frame taken, for the box editor: written once per run.
    if (st.done && st.preview.size() == size_t(engine::hud::kPreviewWidth) * engine::hud::kPreviewHeight * 3 &&
        st.revision != impl_->hudPreviewRevision) {
        const QString dir = QStandardPaths::writableLocation(QStandardPaths::TempLocation);
        const QString path = QDir(dir).filePath(QStringLiteral("pushfps-hud-%1.png").arg(qulonglong(st.revision)));
        const QImage image(st.preview.data(), int(engine::hud::kPreviewWidth), int(engine::hud::kPreviewHeight),
                           int(engine::hud::kPreviewWidth * 3), QImage::Format_RGB888);
        if (image.save(path)) {
            if (!impl_->hudPreviewPath.isEmpty() && impl_->hudPreviewPath != path) QFile::remove(impl_->hudPreviewPath);
            impl_->hudPreviewPath = path;
        }
        impl_->hudPreviewRevision = st.revision;
    }
    m["preview"] = st.done && !impl_->hudPreviewPath.isEmpty() && st.revision == impl_->hudPreviewRevision
        ? QUrl::fromLocalFile(impl_->hudPreviewPath).toString() : QString();
    return m;
}

// --- PushFPS before/after comparison clips ------------------------------------
namespace {
// The comparison clip's two badges, drawn here (UI thread) as straight-alpha RGBA and blended
// onto the video by the recorder (engine/RecordingCompare.h). Both are dark translucent pills:
//  - console side: a grey dot, the word "Console" and its frame rate;
//  - PushFPS side: the PushFPS logo (qml/Veyra/pushfps-badge-logo.png) and its frame rate,
//    with a logo-green outline and "FPS" in logo green.
// Sized for the picture height; the recorder scales them when the recorded size differs.
constexpr QRgb kBadgeGreen = 0xff8df237; // the logo green (Brand rule)
QFont badgeFont(int pixels, int weight) {
    QFont font(QStringLiteral("Bahnschrift"));
    font.setStyleHint(QFont::SansSerif);
    font.setPixelSize(std::max(8, pixels));
    font.setWeight(QFont::Weight(weight));
    return font;
}
veyra::engine::RecordingLabel labelOf(const QImage& painted) {
    const QImage image = painted.convertToFormat(QImage::Format_RGBA8888); // straight alpha, R G B A bytes
    veyra::engine::RecordingLabel label;
    label.width = uint32_t(image.width()); label.height = uint32_t(image.height());
    label.rgba.resize(size_t(image.width()) * image.height() * 4);
    for (int y = 0; y < image.height(); ++y)
        std::memcpy(label.rgba.data() + size_t(y) * image.width() * 4, image.constScanLine(y), size_t(image.width()) * 4);
    return label;
}
veyra::engine::RecordingLabel drawCompareBadge(bool pushFps, const QString& word, int fps, uint32_t pictureHeight) {
    const int text = std::max(14, int(pictureHeight / 30));             // 36 px at 1080p
    const int height = int(std::lround(text * 1.9)) & ~1;
    const int pad = int(std::lround(text * 0.8));
    const int gap = int(std::lround(text * 0.55));
    const qreal outline = std::max<qreal>(1.5, pictureHeight / 540.0);
    const QFont label = badgeFont(text, QFont::Medium), number = badgeFont(text, QFont::Bold), unit = badgeFont(int(text * 0.72), QFont::DemiBold);
    const QString value = QString::number(fps), fpsText = QStringLiteral("FPS");
    const QFontMetricsF ml(label), mn(number), mu(unit);
    // The left part: the logo, or a dot and the word.
    QImage logo;
    if (pushFps) {
        logo = QImage(QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("qml/Veyra/pushfps-badge-logo.png")));
        if (!logo.isNull()) logo = logo.scaledToHeight(int(std::lround(text * 1.55)), Qt::SmoothTransformation);
    }
    const qreal dot = text * 0.42;
    qreal leftWidth;
    if (pushFps && !logo.isNull()) leftWidth = logo.width();
    else if (pushFps) leftWidth = QFontMetricsF(badgeFont(text, QFont::Bold)).horizontalAdvance(QStringLiteral("PushFPS"));
    else leftWidth = dot + gap * 0.7 + ml.horizontalAdvance(word);
    const qreal valueWidth = mn.horizontalAdvance(value) + text * 0.18 + mu.horizontalAdvance(fpsText);
    int width = int(std::ceil(pad + leftWidth + gap + outline + gap + valueWidth + pad));
    width += width & 1;

    QImage image(width, height, QImage::Format_RGBA8888_Premultiplied);
    image.fill(Qt::transparent);
    QPainter painter(&image);
    painter.setRenderHints(QPainter::Antialiasing | QPainter::TextAntialiasing | QPainter::SmoothPixmapTransform);
    const QRectF pill(outline / 2, outline / 2, width - outline, height - outline);
    painter.setBrush(pushFps ? QColor(10, 14, 8, 214) : QColor(14, 15, 18, 204));
    painter.setPen(QPen(pushFps ? QColor::fromRgba(kBadgeGreen) : QColor(255, 255, 255, 76), outline));
    painter.drawRoundedRect(pill, pill.height() / 2, pill.height() / 2);
    const qreal mid = height / 2.0;
    qreal x = pad;
    if (pushFps && !logo.isNull()) {
        painter.drawImage(QPointF(x, mid - logo.height() / 2.0), logo);
    } else if (pushFps) {
        const QFont bold = badgeFont(text, QFont::Bold);
        const QFontMetricsF mb(bold);
        painter.setFont(bold);
        const qreal base = mid + (mb.ascent() - mb.descent()) / 2;
        painter.setPen(QColor(245, 245, 245));
        painter.drawText(QPointF(x, base), QStringLiteral("Push"));
        painter.setPen(QColor::fromRgba(kBadgeGreen));
        painter.drawText(QPointF(x + mb.horizontalAdvance(QStringLiteral("Push")), base), fpsText);
    } else {
        painter.setPen(Qt::NoPen);
        painter.setBrush(QColor(154, 160, 166));
        painter.drawEllipse(QPointF(x + dot / 2, mid), dot / 2, dot / 2);
        painter.setFont(label);
        painter.setPen(QColor(205, 208, 214));
        painter.drawText(QPointF(x + dot + gap * 0.7, mid + (ml.ascent() - ml.descent()) / 2), word);
    }
    x += leftWidth + gap;
    // A thin divider between the name and the frame rate.
    painter.setPen(QPen(pushFps ? QColor(141, 242, 55, 110) : QColor(255, 255, 255, 60), outline));
    painter.drawLine(QPointF(x, height * 0.28), QPointF(x, height * 0.72));
    x += outline + gap;
    const qreal base = mid + (mn.ascent() - mn.descent()) / 2;
    painter.setFont(number);
    painter.setPen(QColor(255, 255, 255));
    painter.drawText(QPointF(x, base), value);
    x += mn.horizontalAdvance(value) + text * 0.18;
    painter.setFont(unit);
    painter.setPen(pushFps ? QColor::fromRgba(kBadgeGreen) : QColor(185, 189, 196));
    painter.drawText(QPointF(x, base), fpsText);
    painter.end();
    return labelOf(image);
}
}

bool QmlPlayerBridge::pushStartCompareClip(int seconds, int layout) {
    if (recording()) { emit notice(tr("录制已在进行中"), true); return false; }
    if (!hasSource()) { emit notice(tr("没有正在播放的画面，无法录制"), true); return false; }
    const auto& s = impl_->snapshot;
    if (!s.fgActive) { emit notice(tr("请先开启补帧：对比片段把主机原本的帧率和补帧后的画面放在一起"), true); return false; }
    // XeSS frame generation makes its frames in the swap chain, after the recorder has read the
    // picture: the clip would hold only real frames and both sides would look the same.
    if (engine::presentSinkFrameGeneration(s.applied.frameGenerationBackend)) {
        emit notice(tr("XeSS 补帧的画面在显示时才生成，录不进对比片段。请换用其他补帧方式后再录"), true);
        return false;
    }
    seconds = std::clamp(seconds, 5, 120);
    layout = std::clamp(layout, 0, 2);
    // Video playback (a window, a screen, a file, a web video): the picture repeats each video frame
    // inside the capture's refresh. Without duplicate removal frame generation interpolates between
    // identical pictures and both halves of the clip look equally smooth, so Auto is switched on.
    const QString kindNow = sourceKind();
    const bool videoNow = kindNow == QLatin1String("file") || kindNow == QLatin1String("url") || kindNow == QLatin1String("screen")
        || kindNow == QLatin1String("frameinput");
    if (videoNow && contentRate() == int(engine::ContentRate::Transport)) {
        setContentRate(int(engine::ContentRate::Auto));
        emit notice(tr("已开启去除重复帧（自动）：视频在捕获中会重复帧，否则补帧看不出差别"), false);
        veyra::log::info("push-compare", "duplicate removal set to auto for a video source");
    }
    auto options = recordingOptions();
    options.compare = true;
    options.compareLayout = layout == 2 ? engine::CompareLayout::Vertical
                          : layout == 1 ? engine::CompareLayout::SideBySide : engine::CompareLayout::Split;
    // Frame rates for the labels: the console's own (distinct game frames),
    // and what PushFPS presents.
    const int gameFps = s.contentFps > 1 ? s.contentFps : std::clamp(impl_->prefInt("pushGameFps", 30), 24, 120);
    // What the clip shows: the game rate times the multiplier in use now (the adaptive multiplier's
    // choice, not the configured ceiling), never above the output cap or the display the cap follows.
    // The old label took the ceiling, so a 60 FPS target with a 3X ceiling read "180 FPS".
    const int multiplierNow = s.previewFgMultiplier > 1 ? int(s.previewFgMultiplier) : std::max(2, int(s.applied.multiplier));
    double shown = double(gameFps) * multiplierNow;
    if (outputRateMode() == 2 && outputCustomFps() > 1) shown = std::min(shown, outputCustomFps());
    else if (outputRateMode() == 1 && impl_->displayRefreshHz > 1) shown = std::min(shown, double(impl_->displayRefreshHz));
    const int shownFps = std::max(gameFps, int(std::lround(shown)));
    // Video playback mode (a video file, a web video, a window or screen, the frame input API):
    // the left side is the video's own picture, not a console's.
    const QString kind = sourceKind();
    const bool video = kind == QLatin1String("file") || kind == QLatin1String("url") || kind == QLatin1String("screen")
        || kind == QLatin1String("frameinput");
    const QString leftName = video ? tr("原画") : tr("主机原画");
    const QString leftText = QStringLiteral("%1 · %2 FPS").arg(leftName).arg(gameFps);
    const QString rightText = QStringLiteral("%1 · %2 FPS").arg(QString::fromLatin1(brand::kProductName)).arg(shownFps);
    // Drawn here (UI thread) for the expected picture height; the recorder blends them in.
    // Vertical clips are always 1920 high (RecordingCompare.h); their badges are drawn as for a
    // 1440-high picture, a size that reads well on a phone without covering the game.
    const auto out = s.metrics.resolution.output;
    const bool vertical = layout == 2;
    const uint32_t height = vertical ? 1920u : out.height > 0 ? uint32_t(out.height) : 1080;
    const uint32_t badgeHeight = vertical ? 1440u : height;
    const auto left = drawCompareBadge(false, leftName, gameFps, badgeHeight), right = drawCompareBadge(true, {}, shownFps, badgeHeight);
    // Labels are sized for the picture height; a recorded file of another height (the picture
    // changed size, or the expected height was not known yet) gets them scaled to match.
    options.compareLabels = [left, right, height](uint32_t, uint32_t recorded, engine::RecordingLabel& l, engine::RecordingLabel& r) {
        l = left; r = right;
        if (!recorded || recorded == height) return;
        const double f = double(recorded) / double(height);
        const auto scaled = [f](const engine::RecordingLabel& label) {
            return engine::scaleRecordingLabel(label, std::max(2u, uint32_t(label.width * f)), std::max(2u, uint32_t(label.height * f)));
        };
        l = scaled(left); r = scaled(right);
    };
    std::wstring error;
    if (!impl_->engine.requestRecording(options, error)) { emit notice(uiText(error), true); return false; }
    veyra::log::info("push-compare", std::format("comparison clip seconds={} layout={} labels=\"{}\" / \"{}\" height={}", seconds,
                                                 layout == 2 ? "vertical" : layout == 1 ? "side-by-side" : "split", leftText.toStdString(), rightText.toStdString(), height));
    impl_->recordingState["active"] = true;
    impl_->recordingState["failed"] = false;
    impl_->recordingState["compare"] = true;
    emit recordingChanged();
    const int generation = ++impl_->compareGeneration;
    QTimer::singleShot(seconds * 1000, this, [this, generation] {
        if (generation == impl_->compareGeneration && recording() && impl_->recordingState.value("compare").toBool())
            stopRecording(QStringLiteral("compare-timer"));
    });
    emit notice(vertical ? tr("正在录制 %1 秒的竖屏对比片段：上面是主机原本的帧率，下面是 PushFPS").arg(seconds)
                         : tr("正在录制 %1 秒的对比片段：左边是主机原本的帧率，右边是 PushFPS").arg(seconds), false);
    return true;
}


// PushFPS 窗口置顶. HWND_TOPMOST through SetWindowPos changes only the z-order: Qt's own
// WindowStaysOnTopHint can recreate the native window, which the video child window cannot follow.
bool QmlPlayerBridge::pushSetAlwaysOnTop(QObject* window, bool onTop) {
    auto* w = qobject_cast<QWindow*>(window);
    if (!w) return false;
    const auto hwnd = reinterpret_cast<HWND>(w->winId());
    if (!hwnd) return false;
    const BOOL ok = SetWindowPos(hwnd, onTop ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    if (!ok) veyra::log::warn("push-ontop", std::format("SetWindowPos failed error={}", GetLastError()));
    return ok != FALSE;
}

}

// --- PushFPS ground-truth quality test (engine/PushQualityProbe.h) -----------------------------
namespace veyra::ui {
bool QmlPlayerBridge::pushQualityBegin(int seconds) {
    if (!hasSource()) { emit notice(tr("请先连接画面"), true); return false; }
    engine::PushQualityProbe::Options o;
    o.seconds = uint32_t(std::clamp(seconds, 2, 30));
    // The HUD boxes: the exclusion regions already set (game preset, HUD detection or by hand).
    const QVariantMap ex = exclusionState();
    if (ex.value(QStringLiteral("enabled")).toBool())
        for (const auto& v : ex.value(QStringLiteral("regions")).toList()) {
            const auto r = v.toMap();
            o.hud.push_back({float(r.value("left").toDouble()), float(r.value("top").toDouble()), float(r.value("right").toDouble()), float(r.value("bottom").toDouble())});
        }
    impl_->engine.startQualityTest(o);
    return true;
}
void QmlPlayerBridge::pushQualityCancel() { impl_->engine.cancelQualityTest(); }
QVariantMap QmlPlayerBridge::pushQualityStatus() {
    const auto st = impl_->engine.qualityTest();
    const auto& r = st.report;
    return QVariantMap{
        {"running", st.running}, {"done", st.done}, {"failed", st.failed},
        {"error", st.error.empty() ? QString() : uiText(st.error)},
        {"samples", int(st.samples)}, {"target", int(st.target)}, {"withheld", qulonglong(st.withheld)},
        {"psnr", r.psnr}, {"blendPsnr", r.blendPsnr}, {"gainOverBlend", r.gainOverBlend()}, {"realPsnr", r.realPsnr},
        {"hudPsnr", r.hudPsnr}, {"hudSamples", int(r.hudSamples)}, {"meanError", r.meanError}, {"badShare", r.badShare},
        {"onTime", r.onTimeShare()}, {"generatedShown", qulonglong(r.generatedShown)}, {"score", r.score()},
        {"revision", qulonglong(st.revision)}};
}
} // namespace veyra::ui

namespace veyra::ui {
// PushFlow too slow for the frame budget. The engine skips every pair it cannot finish in time, so a
// tier this graphics card cannot sustain shows as "PushFlow stuck at the game's frame rate" with no
// error anywhere. After the budget has skipped nearly every pair for eight seconds in a row (output
// under 1.25x the game's rate), PushFlow moves one tier down and says why; on the Fast tier it says
// what else would help, once per source. A tier the user picks again after that is left alone.
void QmlPlayerBridge::pushFlowBudgetWatch() {
    auto& w = impl_->pushFlowWatch;
    const auto now = std::chrono::steady_clock::now();
    if (now - w.last < std::chrono::seconds(1)) return;
    w.last = now;
    // Experiments VEYRA_EXP_RP_GOVERNOR / VEYRA_EXP_RP_GPU_BUDGET (PushSlipstream.cpp); nothing without them.
    const bool gpuBudgetApplies = pushSlipstreamWatch();
    const auto& s = impl_->snapshot;
    // The cadence notice (same second tick): the game is set to 30 FPS, the capture runs at 60 and
    // automatic duplicate removal still sees a new picture in every sample. Some capture cards add
    // noise to repeated pictures; frame generation then works on 17 ms pairs and live play judders.
    // The quick setup has the one-click fix; this says so once per source, on whatever page is open.
    // It is not switched automatically: a game that really runs at 60 would be halved.
    {
        const bool mismatch = s.running && s.capture && s.fgActive && contentRate() == int(engine::ContentRate::Auto) &&
            // (An unset game frame rate is the quick setup's default, 30.)
            impl_->prefs.value(QStringLiteral("pushGameFps"), 30).toInt() == 30 && std::abs(s.captureFps - 60.0) < 3.0 && s.contentFps > 45;
        w.cadenceSeconds = mismatch ? w.cadenceSeconds + 1 : 0;
        if (w.cadenceSeconds >= 8 && w.cadenceSession != s.sessionId) {
            w.cadenceSession = s.sessionId;
            veyra::log::warn("push-cadence", std::format("game set to 30 but content measured {} at capture {:.1f}; suggested the fixed 60->30 mode", s.contentFps, s.captureFps));
            emit notice(tr("游戏帧率设为 30，但每一帧采集画面都被当作新画面（%1 FPS），实时画面会不如录像流畅。如果游戏确实是 30 FPS，请在快速设置里把去重改为「60→30」").arg(s.contentFps), false);
        }
    }
    const auto reset = [&] { w.starved = 0; w.settledSeconds = 0; };
    // VEYRA_EXP_RP_GPU_BUDGET=apply steps the tier itself: never both.
    if (gpuBudgetApplies || !s.running || !s.fgActive || s.pushFlowPrecision.empty() || fgBackendName() != QLatin1String("pushflow")) { reset(); return; }
    // "Optimise for my PC" measures every tier itself: never change one under it.
    const QString optimizing = impl_->prefs.value(QStringLiteral("pushOptimizeRestore")).toString();
    if (engine::pushBenchmarkProbe().active() || impl_->engine.qualityTest().running || (!optimizing.isEmpty() && optimizing != QLatin1String("{}"))) { reset(); return; }
    if (s.sessionId != w.session) { w.session = s.sessionId; w.slowNoticeShown = false; reset(); }
    if (impl_->facade.applying() || s.applying || s.desired.revision != s.applied.revision) { reset(); return; }
    if (s.applied.revision != w.revision) {
        if (w.awaitingOwn) { w.loweredRevision = s.applied.revision; w.awaitingOwn = false; }
        else if (w.loweredRevision && w.loweredFrom >= 0 && vfgQuality() >= w.loweredFrom) w.userChose = true;
        w.revision = s.applied.revision;
        reset();
    }
    if (++w.settledSeconds <= 4) return;   // the budget learns its costs first
    const double content = double(s.contentFps), output = s.submissionFps.value_or(0);
    const bool starved = s.fgBudgetLimited && content > 1 && output > 0 && output < content * 1.25;
    // One second in which a probe got a few frames through (FgCostSettling retries after 2, 4, then
    // every 8 s) takes two off instead of starting the count again.
    w.starved = starved ? w.starved + 1 : std::max(0, w.starved - 2);
    if (w.starved < 8 || w.userChose) return;
    w.starved = 0;
    const int tier = std::clamp(vfgQuality(), 0, 2);
    const QString names[3] = {tr("快速"), tr("均衡"), tr("高质量")};
    const QString ms = QString::number(s.pushFlowP50Ms, 'f', 1);
    veyra::log::warn("pushflow-watch", std::format("budget skipped nearly every pair for 8 s: content={:.1f} output={:.1f} network p50={:.1f} ms tier={}",
        content, output, s.pushFlowP50Ms, tier));
    if (tier > 0) {
        w.loweredFrom = tier;
        w.awaitingOwn = true;
        setVfgQuality(tier - 1);
        emit notice(tr("PushFlow 在%1档每帧需要 %2 ms，这块显卡跟不上当前帧率，几乎每一对画面都被跳过。已自动换成%3档")
            .arg(names[tier], ms, names[tier - 1]), false);
    } else if (!w.slowNoticeShown) {
        w.slowNoticeShown = true;
        emit notice(tr("PushFlow 即使在快速档每帧也需要 %1 ms，这块显卡跟不上当前帧率，几乎没有补出的画面。可以降低输出分辨率、改用 2×，或换一种补帧方式（FSR、DLSS、AMD FRC）")
            .arg(ms), false);
    }
}
}  // namespace veyra::ui

namespace veyra::ui {
bool QmlPlayerBridge::pushFlowHalfTesting() const { return impl_->pushFlowHalfTest != nullptr; }

// Half precision runs PushFlow's network roughly twice as fast on most cards, but whether the fp16
// model works depends on the graphics card, driver and DirectML: on Windows' software renderer it
// removed the D3D12 device. So it is tested in a separate process (PushFlowBench.exe, shipped next to
// PushFPS.exe): if the driver faults, that process ends and PushFPS keeps running.
bool QmlPlayerBridge::pushTestPushFlowHalf() {
    if (impl_->pushFlowHalfTest) return false;
    if (impl_->snapshot.running) { emit notice(tr("请先停止播放再测试：测试会占用显卡几秒钟"), true); return false; }
    const QString exe = QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("PushFlowBench.exe"));
    if (!QFileInfo::exists(exe)) { emit notice(tr("没有找到 PushFlowBench.exe，请重新安装 PushFPS"), true); return false; }
    const QString out = QDir(QStandardPaths::writableLocation(QStandardPaths::TempLocation)).filePath(QStringLiteral("pushfps-fp16-probe.json"));
    QFile::remove(out);
    QStringList args{QStringLiteral("--fp16-probe"), QStringLiteral("--out"), out};
    if (const uint64_t luid = gfx::preferredAdapterLuid()) args << QStringLiteral("--adapter-luid") << QString::number(luid);
    auto* proc = new QProcess(this);
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.remove(QStringLiteral("VEYRA_PUSHFLOW_PRECISION"));
    proc->setProcessEnvironment(env);
    proc->setProgram(exe);
    proc->setArguments(args);
    proc->setProcessChannelMode(QProcess::MergedChannels);
    impl_->pushFlowHalfTest = proc;
    auto* timeout = new QTimer(proc);
    timeout->setSingleShot(true);
    connect(timeout, &QTimer::timeout, proc, [proc] { proc->kill(); });
    connect(proc, &QProcess::finished, this, [this, proc, out](int code, QProcess::ExitStatus status) {
        const QByteArray console = proc->readAll();
        impl_->pushFlowHalfTest = nullptr;
        proc->deleteLater();
        QFile file(out);
        QJsonObject r;
        if (file.open(QIODevice::ReadOnly)) r = QJsonDocument::fromJson(file.readAll()).object();
        file.close();
        QFile::remove(out);
        const bool crashed = status != QProcess::NormalExit || code != 0 || r.isEmpty();
        veyra::log::info("pushflow", std::format("fp16 probe exit={} crashed={} result={} output={}", code, crashed ? 1 : 0,
            QJsonDocument(r).toJson(QJsonDocument::Compact).toStdString(), console.left(400).simplified().toStdString()));
        if (crashed) { r = QJsonObject{{QStringLiteral("ok"), false}, {QStringLiteral("reason"), QStringLiteral("probe-stopped")}}; }
        r[QStringLiteral("when")] = QDateTime::currentDateTime().toString(Qt::ISODate);
        const bool ok = r.value(QStringLiteral("ok")).toBool();
        setPreference(QStringLiteral("pushFlowHalfProbe"), QString::fromUtf8(QJsonDocument(r).toJson(QJsonDocument::Compact)));
        setPreference(QStringLiteral("pushFlowHalf"), ok);
        const QString reason = r.value(QStringLiteral("reason")).toString();
        const QString full = QString::number(r.value(QStringLiteral("fullMs")).toDouble(), 'f', 1), half = QString::number(r.value(QStringLiteral("halfMs")).toDouble(), 'f', 1);
        if (ok)
            emit notice(tr("半精度在这块显卡上可用：每帧 %1 ms，全精度 %2 ms，画面一致（%3 dB）。已开启，下次启动 PushFlow 时生效")
                .arg(half, full, QString::number(r.value(QStringLiteral("matchDb")).toDouble(), 'f', 1)), false);
        else if (reason == QLatin1String("not-faster"))
            emit notice(tr("半精度在这块显卡上没有更快（%1 ms，全精度 %2 ms），继续使用全精度").arg(half, full), false);
        else if (reason == QLatin1String("fp16-mismatch"))
            emit notice(tr("半精度的画面和全精度不一致（%1 dB），继续使用全精度").arg(QString::number(r.value(QStringLiteral("matchDb")).toDouble(), 'f', 1)), false);
        else
            emit notice(tr("半精度测试没有完成（显卡驱动或 DirectML 在半精度下出错），继续使用全精度。PushFPS 不受影响"), false);
    });
    proc->start();
    if (!proc->waitForStarted(5000)) {
        impl_->pushFlowHalfTest = nullptr;
        proc->deleteLater();
        emit notice(tr("PushFlowBench.exe 无法启动"), true);
        return false;
    }
    timeout->start(180000);
    return true;
}
}  // namespace veyra::ui
