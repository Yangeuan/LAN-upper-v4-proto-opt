#include "workspace_preset_io.h"

#include "waveformmodel.h"

#include <QColor>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QSaveFile>
#include <QSettings>

namespace WorkspacePresetIo {

void migrateLegacyNetworkSettings()
{
    QSettings settings;
    if (settings.contains(QStringLiteral("network/address"))) return;
    static const char *const kLegacyApps[] = {"WD6522ScopeV3", "WD6522Scope"};
    for (const char *appName : kLegacyApps) {
        QSettings legacy(QStringLiteral("WDDAQ"), QString::fromLatin1(appName));
        if (!legacy.contains(QStringLiteral("network/address"))) continue;
        settings.setValue(QStringLiteral("network/address"), legacy.value(QStringLiteral("network/address")));
        if (legacy.contains(QStringLiteral("network/port")))
            settings.setValue(QStringLiteral("network/port"), legacy.value(QStringLiteral("network/port")));
        if (legacy.contains(QStringLiteral("network/share")))
            settings.setValue(QStringLiteral("network/share"), legacy.value(QStringLiteral("network/share")));
        break;
    }
}

bool saveJsonToFile(const QString &filePath, const QJsonObject &obj, QString *errOut)
{
    QSaveFile file(filePath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        if (errOut) *errOut = file.errorString();
        return false;
    }
    const QJsonDocument doc(obj);
    const QByteArray bytes = doc.toJson(QJsonDocument::Indented);
    if (file.write(bytes) != bytes.size() || !file.commit()) {
        if (errOut) *errOut = file.errorString();
        return false;
    }
    return true;
}

bool loadJsonFromFile(const QString &filePath, QJsonObject &outObj, QString *errOut)
{
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        if (errOut) *errOut = file.errorString();
        return false;
    }
    QJsonParseError parseErr{};
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &parseErr);
    if (parseErr.error != QJsonParseError::NoError || !doc.isObject()) {
        if (errOut) *errOut = parseErr.errorString();
        return false;
    }
    outObj = doc.object();
    return true;
}

void saveLayoutToSettings(const QJsonObject &obj)
{
    QSettings settings;
    const QJsonDocument doc(obj);
    settings.setValue(QStringLiteral("state/layoutJson"), QString::fromUtf8(doc.toJson(QJsonDocument::Compact)));
}

bool loadLayoutFromSettings(QJsonObject &outObj)
{
    QSettings settings;
    const QString json = settings.value(QStringLiteral("state/layoutJson")).toString();
    if (json.isEmpty()) return false;
    const QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8());
    if (!doc.isObject()) return false;
    outObj = doc.object();
    return true;
}

void clearSavedLayout()
{
    QSettings settings;
    settings.remove(QStringLiteral("state/layoutJson"));
    settings.remove(QStringLiteral("window/v4Geometry"));
    settings.remove(QStringLiteral("window/v4DockState"));
    settings.remove(QStringLiteral("window/v4DockStateVersion"));
}

QJsonObject serialConfigToJson(const SerialDecoderConfig &cfg, bool panelVisible)
{
    QJsonObject serObj;
    serObj.insert(QStringLiteral("enabled"), cfg.enabled);
    serObj.insert(QStringLiteral("protocol"), int(cfg.protocol));
    serObj.insert(QStringLiteral("differential"), cfg.differential);
    serObj.insert(QStringLiteral("chA"), cfg.chA);
    serObj.insert(QStringLiteral("chB"), cfg.chB);
    serObj.insert(QStringLiteral("enableRx"), cfg.enableRx);
    serObj.insert(QStringLiteral("rxChA"), cfg.rxChA);
    serObj.insert(QStringLiteral("rxChB"), cfg.rxChB);
    serObj.insert(QStringLiteral("baudRate"), cfg.baudRate);
    serObj.insert(QStringLiteral("dataBits"), cfg.dataBits);
    serObj.insert(QStringLiteral("parity"), int(cfg.parity));
    serObj.insert(QStringLiteral("stopBits"), cfg.stopBits);
    serObj.insert(QStringLiteral("bitOrder"), int(cfg.bitOrder));
    serObj.insert(QStringLiteral("thresholdV"), cfg.thresholdV);
    serObj.insert(QStringLiteral("hysteresisV"), cfg.hysteresisV);
    serObj.insert(QStringLiteral("invertLogic"), cfg.invertLogic);
    serObj.insert(QStringLiteral("packetGapChars"), cfg.packetGapChars);
    serObj.insert(QStringLiteral("radix"), int(cfg.radix));
    serObj.insert(QStringLiteral("showBusOverlay"), cfg.showBusOverlay);
    serObj.insert(QStringLiteral("showDiffTrace"), cfg.showDiffTrace);
    serObj.insert(QStringLiteral("showThresholdLine"), cfg.showThresholdLine);
    serObj.insert(QStringLiteral("panelVisible"), panelVisible);
    return serObj;
}

SerialDecoderConfig serialConfigFromJson(const QJsonObject &serObj, bool *outPanelVisible)
{
    SerialDecoderConfig sc;
    if (!serObj.isEmpty()) {
        sc.enabled = serObj.value(QStringLiteral("enabled")).toBool(false);
        sc.protocol = static_cast<SerialProtocol>(qBound(0, serObj.value(QStringLiteral("protocol")).toInt(0), 3));
        sc.differential = serObj.value(QStringLiteral("differential")).toBool(false);
        sc.chA = qBound(0, serObj.value(QStringLiteral("chA")).toInt(0), 31);
        sc.chB = qBound(0, serObj.value(QStringLiteral("chB")).toInt(1), 31);
        sc.enableRx = serObj.value(QStringLiteral("enableRx")).toBool(true);
        sc.rxChA = qBound(0, serObj.value(QStringLiteral("rxChA")).toInt(2), 31);
        sc.rxChB = qBound(0, serObj.value(QStringLiteral("rxChB")).toInt(3), 31);
        sc.baudRate = qBound(50, serObj.value(QStringLiteral("baudRate")).toInt(115200), 50000000);
        sc.dataBits = qBound(5, serObj.value(QStringLiteral("dataBits")).toInt(8), 9);
        sc.parity = static_cast<SerialParity>(qBound(0, serObj.value(QStringLiteral("parity")).toInt(0), 4));
        sc.stopBits = qBound(1.0, serObj.value(QStringLiteral("stopBits")).toDouble(1.0), 2.0);
        sc.bitOrder = static_cast<SerialBitOrder>(qBound(0, serObj.value(QStringLiteral("bitOrder")).toInt(0), 1));
        sc.thresholdV = qBound(-25.0, serObj.value(QStringLiteral("thresholdV")).toDouble(1.65), 25.0);
        sc.hysteresisV = qBound(0.0, serObj.value(QStringLiteral("hysteresisV")).toDouble(0.20), 10.0);
        sc.invertLogic = serObj.value(QStringLiteral("invertLogic")).toBool(false);
        sc.packetGapChars = qBound(0.5, serObj.value(QStringLiteral("packetGapChars")).toDouble(3.5), 50.0);
        sc.radix = static_cast<SerialDisplayRadix>(qBound(0, serObj.value(QStringLiteral("radix")).toInt(0), 3));
        sc.showBusOverlay = serObj.value(QStringLiteral("showBusOverlay")).toBool(true);
        sc.showDiffTrace = serObj.value(QStringLiteral("showDiffTrace")).toBool(true);
        sc.showThresholdLine = serObj.value(QStringLiteral("showThresholdLine")).toBool(false);
    }
    if (outPanelVisible)
        *outPanelVisible = !serObj.isEmpty() && serObj.value(QStringLiteral("panelVisible")).toBool(sc.enabled);
    return sc;
}

QJsonObject spiConfigToJson(const SpiDecoderConfig &cfg)
{
    QJsonObject spiObj;
    spiObj.insert(QStringLiteral("enabled"), cfg.enabled);
    spiObj.insert(QStringLiteral("sclkCh"), cfg.sclkCh);
    spiObj.insert(QStringLiteral("mosiCh"), cfg.mosiCh);
    spiObj.insert(QStringLiteral("misoCh"), cfg.misoCh);
    spiObj.insert(QStringLiteral("csCh"), cfg.csCh);
    spiObj.insert(QStringLiteral("cpol"), cfg.cpol);
    spiObj.insert(QStringLiteral("cpha"), cfg.cpha);
    spiObj.insert(QStringLiteral("wordBits"), cfg.wordBits);
    spiObj.insert(QStringLiteral("bitOrder"), int(cfg.bitOrder));
    spiObj.insert(QStringLiteral("csActiveLow"), cfg.csActiveLow);
    spiObj.insert(QStringLiteral("idleTimeoutUs"), cfg.idleTimeoutUs);
    spiObj.insert(QStringLiteral("thresholdV"), cfg.thresholdV);
    spiObj.insert(QStringLiteral("hysteresisV"), cfg.hysteresisV);
    spiObj.insert(QStringLiteral("perChannelThreshold"), cfg.perChannelThreshold);
    spiObj.insert(QStringLiteral("sclkThreshV"), cfg.sclkThreshV);
    spiObj.insert(QStringLiteral("mosiThreshV"), cfg.mosiThreshV);
    spiObj.insert(QStringLiteral("misoThreshV"), cfg.misoThreshV);
    spiObj.insert(QStringLiteral("csThreshV"), cfg.csThreshV);
    spiObj.insert(QStringLiteral("radix"), int(cfg.radix));
    spiObj.insert(QStringLiteral("showBusOverlay"), cfg.showBusOverlay);
    spiObj.insert(QStringLiteral("showThresholdLine"), cfg.showThresholdLine);
    return spiObj;
}

SpiDecoderConfig spiConfigFromJson(const QJsonObject &spiObj)
{
    SpiDecoderConfig sc;
    if (spiObj.isEmpty())
        return sc;

    sc.enabled = spiObj.value(QStringLiteral("enabled")).toBool(false);
    sc.sclkCh = qBound(0, spiObj.value(QStringLiteral("sclkCh")).toInt(0), 31);
    sc.mosiCh = qBound(-1, spiObj.value(QStringLiteral("mosiCh")).toInt(1), 31);
    sc.misoCh = qBound(-1, spiObj.value(QStringLiteral("misoCh")).toInt(2), 31);
    sc.csCh = qBound(-1, spiObj.value(QStringLiteral("csCh")).toInt(3), 31);
    sc.cpol = qBound(0, spiObj.value(QStringLiteral("cpol")).toInt(0), 1);
    sc.cpha = qBound(0, spiObj.value(QStringLiteral("cpha")).toInt(0), 1);
    sc.wordBits = qBound(4, spiObj.value(QStringLiteral("wordBits")).toInt(8), 32);
    sc.bitOrder = static_cast<SerialBitOrder>(
        qBound(0, spiObj.value(QStringLiteral("bitOrder")).toInt(int(SerialBitOrder::MsbFirst)), 1));
    sc.csActiveLow = spiObj.value(QStringLiteral("csActiveLow")).toBool(true);
    sc.idleTimeoutUs = qBound(0.05, spiObj.value(QStringLiteral("idleTimeoutUs")).toDouble(10.0), 10000.0);
    sc.thresholdV = qBound(-25.0, spiObj.value(QStringLiteral("thresholdV")).toDouble(1.65), 25.0);
    sc.hysteresisV = qBound(0.0, spiObj.value(QStringLiteral("hysteresisV")).toDouble(0.20), 10.0);
    sc.perChannelThreshold = spiObj.value(QStringLiteral("perChannelThreshold")).toBool(false);
    sc.sclkThreshV = qBound(-25.0, spiObj.value(QStringLiteral("sclkThreshV")).toDouble(sc.thresholdV), 25.0);
    sc.mosiThreshV = qBound(-25.0, spiObj.value(QStringLiteral("mosiThreshV")).toDouble(sc.thresholdV), 25.0);
    sc.misoThreshV = qBound(-25.0, spiObj.value(QStringLiteral("misoThreshV")).toDouble(sc.thresholdV), 25.0);
    sc.csThreshV = qBound(-25.0, spiObj.value(QStringLiteral("csThreshV")).toDouble(sc.thresholdV), 25.0);
    sc.radix = static_cast<SerialDisplayRadix>(
        qBound(0, spiObj.value(QStringLiteral("radix")).toInt(int(SerialDisplayRadix::Hex)), 3));
    sc.showBusOverlay = spiObj.value(QStringLiteral("showBusOverlay")).toBool(true);
    sc.showThresholdLine = spiObj.value(QStringLiteral("showThresholdLine")).toBool(false);
    return sc;
}

QJsonObject mathConfigToJson(const MathConfig &mc)
{
    QJsonObject mathObj;
    mathObj.insert(QStringLiteral("enabled"), mc.enabled);
    mathObj.insert(QStringLiteral("op"), int(mc.op));
    mathObj.insert(QStringLiteral("srcA"), mc.srcA);
    mathObj.insert(QStringLiteral("srcB"), mc.srcB);
    mathObj.insert(QStringLiteral("scalePerDiv"), mc.scalePerDiv);
    mathObj.insert(QStringLiteral("offsetVal"), mc.offsetVal);
    return mathObj;
}

MathConfig mathConfigFromJson(const QJsonObject &mathObj, const MathConfig &fallback)
{
    if (mathObj.isEmpty()) return fallback;
    MathConfig mc = fallback;
    mc.enabled = mathObj.value(QStringLiteral("enabled")).toBool(false);
    mc.op = static_cast<MathOp>(qBound(0, mathObj.value(QStringLiteral("op")).toInt(0), 5));
    mc.srcA = qBound(0, mathObj.value(QStringLiteral("srcA")).toInt(0), 31);
    mc.srcB = qBound(0, mathObj.value(QStringLiteral("srcB")).toInt(1), 31);
    mc.scalePerDiv = qBound(0.001, mathObj.value(QStringLiteral("scalePerDiv")).toDouble(1.0), 10000.0);
    mc.offsetVal = mathObj.value(QStringLiteral("offsetVal")).toDouble(0.0);
    return mc;
}

QJsonObject fftConfigToJson(const FftConfig &fc)
{
    QJsonObject fftObj;
    fftObj.insert(QStringLiteral("enabled"), fc.enabled);
    fftObj.insert(QStringLiteral("sourceCh"), fc.sourceCh);
    fftObj.insert(QStringLiteral("window"), int(fc.window));
    fftObj.insert(QStringLiteral("unitDbv"), fc.unitDbv);
    fftObj.insert(QStringLiteral("samplePoints"), fc.samplePoints);
    fftObj.insert(QStringLiteral("startHz"), fc.startHz);
    fftObj.insert(QStringLiteral("stopHz"), fc.stopHz);
    return fftObj;
}

FftConfig fftConfigFromJson(const QJsonObject &fftObj)
{
    FftConfig fc;
    if (!fftObj.isEmpty()) {
        fc.enabled = fftObj.value(QStringLiteral("enabled")).toBool(false);
        fc.sourceCh = qBound(0, fftObj.value(QStringLiteral("sourceCh")).toInt(0), 31);
        fc.window = static_cast<FftWindow>(qBound(0, fftObj.value(QStringLiteral("window")).toInt(0), 4));
        fc.unitDbv = fftObj.value(QStringLiteral("unitDbv")).toBool(true);
        const int points = fftObj.value(QStringLiteral("samplePoints")).toInt();
        if (FftConfig::supportsSamplePoints(points)) fc.samplePoints = points;
        fc.startHz = qBound(0.0, fftObj.value(QStringLiteral("startHz")).toDouble(), 1.0e9);
        fc.stopHz = qBound(0.0, fftObj.value(QStringLiteral("stopHz")).toDouble(), 1.0e9);
        if (fc.stopHz > 0.0 && fc.stopHz <= fc.startHz) {
            fc.startHz = 0.0;
            fc.stopHz = 0.0;
        }
    }
    return fc;
}

QJsonObject eyeDiagramConfigToJson(const EyeDiagramConfig &cfg)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("sourceChannel"), cfg.sourceChannel);
    obj.insert(QStringLiteral("differential"), cfg.differential);
    obj.insert(QStringLiteral("diffNegChannel"), cfg.diffNegChannel);
    obj.insert(QStringLiteral("clockMode"), int(cfg.clockMode));
    obj.insert(QStringLiteral("extClockChannel"), cfg.extClockChannel);
    obj.insert(QStringLiteral("extClockEdge"), int(cfg.extClockEdge));
    obj.insert(QStringLiteral("extClockThresholdV"), cfg.extClockThresholdV);
    obj.insert(QStringLiteral("autoBitRate"), cfg.autoBitRate);
    obj.insert(QStringLiteral("nominalBitRateHz"), cfg.nominalBitRateHz);
    obj.insert(QStringLiteral("pllBandwidthRatio"), cfg.pllBandwidthRatio);
    obj.insert(QStringLiteral("uiSpan"), cfg.uiSpan);
    obj.insert(QStringLiteral("maxTraces"), cfg.maxTraces);
    obj.insert(QStringLiteral("maskEnabled"), cfg.maskEnabled);
    obj.insert(QStringLiteral("maskHalfWidthUi"), cfg.maskHalfWidthUi);
    obj.insert(QStringLiteral("maskHalfHeightV"), cfg.maskHalfHeightV);
    return obj;
}

EyeDiagramConfig eyeDiagramConfigFromJson(const QJsonObject &obj)
{
    EyeDiagramConfig cfg;
    cfg.autoBitRate = true;
    if (obj.isEmpty()) return cfg;
    cfg.sourceChannel = qBound(0, obj.value(QStringLiteral("sourceChannel")).toInt(0), 31);
    cfg.differential = obj.value(QStringLiteral("differential")).toBool(false);
    cfg.diffNegChannel = qBound(0, obj.value(QStringLiteral("diffNegChannel")).toInt(1), 31);
    cfg.clockMode = static_cast<EyeDiagramConfig::ClockMode>(
        qBound(0, obj.value(QStringLiteral("clockMode")).toInt(0), 1));
    cfg.extClockChannel = qBound(0, obj.value(QStringLiteral("extClockChannel")).toInt(2), 31);
    cfg.extClockEdge = static_cast<EyeDiagramConfig::Edge>(
        qBound(0, obj.value(QStringLiteral("extClockEdge")).toInt(0), 2));
    cfg.extClockThresholdV = qBound(-1000.0, obj.value(QStringLiteral("extClockThresholdV")).toDouble(0.0), 1000.0);
    cfg.autoBitRate = obj.value(QStringLiteral("autoBitRate")).toBool(true);
    cfg.nominalBitRateHz = qBound(1.0, obj.value(QStringLiteral("nominalBitRateHz")).toDouble(10e6), 1e9);
    cfg.pllBandwidthRatio = qBound(0.0001, obj.value(QStringLiteral("pllBandwidthRatio")).toDouble(0.02), 1.0);
    cfg.uiSpan = qBound(1.0, obj.value(QStringLiteral("uiSpan")).toDouble(2.0), 10.0);
    cfg.maxTraces = qBound(1, obj.value(QStringLiteral("maxTraces")).toInt(2000), 20000);
    cfg.maskEnabled = obj.value(QStringLiteral("maskEnabled")).toBool(false);
    cfg.maskHalfWidthUi = qBound(0.01, obj.value(QStringLiteral("maskHalfWidthUi")).toDouble(0.20), 0.5);
    cfg.maskHalfHeightV = qBound(0.000001, obj.value(QStringLiteral("maskHalfHeightV")).toDouble(0.35), 1000.0);
    return cfg;
}

QJsonObject channelToJson(const ChannelData &cd)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("enabled"), cd.enabled);
    obj.insert(QStringLiteral("visible"), cd.visible);
    obj.insert(QStringLiteral("alias"), cd.alias);
    obj.insert(QStringLiteral("color"), cd.color.name());
    obj.insert(QStringLiteral("rangeV"), cd.configuredRangeV);
    obj.insert(QStringLiteral("coupling"), int(cd.coupling));
    obj.insert(QStringLiteral("probe"), cd.probe);
    obj.insert(QStringLiteral("unit"), cd.unit);
    obj.insert(QStringLiteral("inverted"), cd.inverted);
    obj.insert(QStringLiteral("bwLimitHz"), cd.bwLimitHz);
    obj.insert(QStringLiteral("displayVdiv"), cd.displayVoltPerDiv);
    obj.insert(QStringLiteral("displayOffset"), cd.displayOffsetV);
    return obj;
}

void applyChannelFromJson(const QJsonObject &obj, ChannelData &cd, int chIndex, bool allowRangeUpdate)
{
    cd.enabled = obj.value(QStringLiteral("enabled")).toBool(chIndex == 0);
    cd.visible = obj.value(QStringLiteral("visible")).toBool(chIndex == 0);
    cd.alias = obj.value(QStringLiteral("alias")).toString();
    const QColor c(obj.value(QStringLiteral("color")).toString());
    if (c.isValid()) cd.color = c;
    if (allowRangeUpdate)
        cd.configuredRangeV = obj.value(QStringLiteral("rangeV")).toDouble(5.0);
    cd.coupling = static_cast<CouplingMode>(qBound(0, obj.value(QStringLiteral("coupling")).toInt(0), 2));
    cd.probe = qBound(0.0001, obj.value(QStringLiteral("probe")).toDouble(1.0), 100000.0);
    const QString unit = obj.value(QStringLiteral("unit")).toString().trimmed().left(6);
    cd.unit = unit.isEmpty() ? QStringLiteral("V") : unit;
    cd.inverted = obj.value(QStringLiteral("inverted")).toBool(false);
    cd.bwLimitHz = 0;
    cd.displayVoltPerDiv = qBound(0.0001, obj.value(QStringLiteral("displayVdiv")).toDouble(1.0), 1000000.0);
    cd.displayOffsetV = obj.value(QStringLiteral("displayOffset")).toDouble(0.0);
}

QJsonObject cursorStateToJson(const CursorWorkspaceState &state)
{
    CursorWorkspaceState norm = state;
    norm.normalize();
    QJsonObject obj;
    obj.insert(QStringLiteral("activeGroup"), norm.activeGroup);
    obj.insert(QStringLiteral("anchor"), static_cast<int>(norm.anchor));
    obj.insert(QStringLiteral("trackAllVisible"), norm.trackAllVisible);
    obj.insert(QStringLiteral("showReadoutCard"), norm.showReadoutCard);
    obj.insert(QStringLiteral("cardNormX"), norm.cardNormPos.x());
    obj.insert(QStringLiteral("cardNormY"), norm.cardNormPos.y());
    QJsonArray groups;
    for (const CursorGroup &g : norm.groups) {
        QJsonObject go;
        go.insert(QStringLiteral("id"), g.id);
        go.insert(QStringLiteral("enabled"), g.enabled);
        go.insert(QStringLiteral("mode"), g.mode);
        go.insert(QStringLiteral("sourceA"), g.sourceA);
        go.insert(QStringLiteral("sourceB"), g.sourceB);
        go.insert(QStringLiteral("sameSource"), g.sameSource);
        go.insert(QStringLiteral("linkDelta"), g.linkDelta);
        go.insert(QStringLiteral("timeAMs"), g.timeAMs);
        go.insert(QStringLiteral("timeBMs"), g.timeBMs);
        go.insert(QStringLiteral("voltA"), g.voltA);
        go.insert(QStringLiteral("voltB"), g.voltB);
        go.insert(QStringLiteral("timeInitialized"), g.timeInitialized);
        go.insert(QStringLiteral("voltInitialized"), g.voltInitialized);
        go.insert(QStringLiteral("screenRatioXA"), g.screenRatioXA);
        go.insert(QStringLiteral("screenRatioXB"), g.screenRatioXB);
        go.insert(QStringLiteral("screenRatioYA"), g.screenRatioYA);
        go.insert(QStringLiteral("screenRatioYB"), g.screenRatioYB);
        go.insert(QStringLiteral("xyXA"), g.xyXA);
        go.insert(QStringLiteral("xyXB"), g.xyXB);
        go.insert(QStringLiteral("xyYA"), g.xyYA);
        go.insert(QStringLiteral("xyYB"), g.xyYB);
        go.insert(QStringLiteral("xyInitialized"), g.xyInitialized);
        groups.append(go);
    }
    obj.insert(QStringLiteral("groups"), groups);
    return obj;
}

CursorWorkspaceState cursorStateFromJson(const QJsonObject &obj)
{
    CursorWorkspaceState state = CursorWorkspaceState::makeDefault();
    if (obj.isEmpty()) return state;

    state.anchor = static_cast<CursorAnchor>(qBound(0, obj.value(QStringLiteral("anchor")).toInt(0), 1));
    state.trackAllVisible = obj.value(QStringLiteral("trackAllVisible")).toBool(false);
    state.showReadoutCard = obj.value(QStringLiteral("showReadoutCard")).toBool(true);
    state.cardNormPos = QPointF(obj.value(QStringLiteral("cardNormX")).toDouble(-1.0),
                                obj.value(QStringLiteral("cardNormY")).toDouble(-1.0));

    const QJsonArray groups = obj.value(QStringLiteral("groups")).toArray();
    if (!groups.isEmpty()) {
        state.groups.clear();
        const int maxSrc = WaveformModel::kMathChannelIndex + WaveformModel::kRefCount;
        for (int i = 0; i < groups.size() && state.groups.size() < kMaxCursorGroups; ++i) {
            const QJsonObject go = groups.at(i).toObject();
            CursorGroup g;
            g.id = qBound(1, go.value(QStringLiteral("id")).toInt(i + 1), kMaxCursorGroups);
            g.enabled = go.value(QStringLiteral("enabled")).toBool(true);
            g.mode = qBound(0, go.value(QStringLiteral("mode")).toInt(0), 4);
            g.sourceA = qBound(0, go.value(QStringLiteral("sourceA")).toInt(0), maxSrc);
            g.sameSource = go.value(QStringLiteral("sameSource")).toBool(true);
            g.sourceB = g.sameSource ? g.sourceA : qBound(0, go.value(QStringLiteral("sourceB")).toInt(0), maxSrc);
            g.linkDelta = go.value(QStringLiteral("linkDelta")).toBool(false);
            g.timeAMs = go.value(QStringLiteral("timeAMs")).toDouble(0.0);
            g.timeBMs = go.value(QStringLiteral("timeBMs")).toDouble(0.0);
            g.voltA = go.value(QStringLiteral("voltA")).toDouble(0.0);
            g.voltB = go.value(QStringLiteral("voltB")).toDouble(0.0);
            g.timeInitialized = go.value(QStringLiteral("timeInitialized")).toBool(false);
            g.voltInitialized = go.value(QStringLiteral("voltInitialized")).toBool(false);
            g.screenRatioXA = go.value(QStringLiteral("screenRatioXA")).toDouble(0.30);
            g.screenRatioXB = go.value(QStringLiteral("screenRatioXB")).toDouble(0.70);
            g.screenRatioYA = go.value(QStringLiteral("screenRatioYA")).toDouble(1.0 / 3.0);
            g.screenRatioYB = go.value(QStringLiteral("screenRatioYB")).toDouble(-1.0 / 3.0);
            g.xyXA = go.value(QStringLiteral("xyXA")).toDouble(-1.0);
            g.xyXB = go.value(QStringLiteral("xyXB")).toDouble(1.0);
            g.xyYA = go.value(QStringLiteral("xyYA")).toDouble(1.0);
            g.xyYB = go.value(QStringLiteral("xyYB")).toDouble(-1.0);
            g.xyInitialized = go.value(QStringLiteral("xyInitialized")).toBool(false);
            state.groups.append(g);
        }
    }
    state.activeGroup = qBound(0, obj.value(QStringLiteral("activeGroup")).toInt(0),
                               qMax(0, state.groups.size() - 1));
    state.normalize();
    return state;
}

} // namespace WorkspacePresetIo
