#include "local_pcie_backend.h"

#include "waveformmodel.h"

#include <QDir>
#include <QFileInfo>
#include <QMetaObject>
#include <QSettings>
#include <QStandardPaths>
#include <QtEndian>
#include <algorithm>
#include <chrono>
#include <cstring>

namespace {
uint32_t popcount32(uint32_t x)
{
    uint32_t c = 0;
    while (x) {
        x &= (x - 1u);
        ++c;
    }
    return c;
}

int64_t nowTaiNs()
{
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::nanoseconds>(now).count() + 37LL * 1000000000LL;
}

int64_t nowMonoNs()
{
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
}

uint32_t clkMaskToRateHz(uint16_t mask)
{
    switch (mask) {
    case FRAME_CLK_1000KHZ: return 1000000u;
    case FRAME_CLK_500KHZ:  return 500000u;
    case FRAME_CLK_250KHZ:  return 250000u;
    case FRAME_CLK_100KHZ:  return 100000u;
    case FRAME_CLK_50KHZ:   return 50000u;
    case FRAME_CLK_25KHZ:   return 25000u;
    case FRAME_CLK_10KHZ:   return 10000u;
    case FRAME_CLK_5KHZ:    return 5000u;
    default:                return 0u;
    }
}

std::vector<int16_t> extractMaskedPlanar(const int16_t *srcPlanar, uint32_t srcMask,
                                         uint32_t dstMask, uint32_t pointsPerCh)
{
    const uint32_t dstCount = popcount32(dstMask);
    std::vector<int16_t> out(size_t(dstCount) * pointsPerCh, 0);
    if (!dstCount || !pointsPerCh) return out;

    uint32_t dstSlot = 0;
    uint32_t srcSlot = 0;
    for (uint32_t ch = 0; ch < WD6522_CHANNEL_COUNT; ++ch) {
        const uint32_t bit = 1u << ch;
        const bool inSrc = (srcMask & bit) != 0u;
        const bool inDst = (dstMask & bit) != 0u;
        if (inSrc && inDst) {
            std::memcpy(out.data() + size_t(dstSlot) * pointsPerCh,
                        srcPlanar + size_t(srcSlot) * pointsPerCh,
                        size_t(pointsPerCh) * sizeof(int16_t));
            ++dstSlot;
        } else if (inDst) {
            ++dstSlot;
        }
        if (inSrc) ++srcSlot;
    }
    return out;
}

std::vector<int16_t> decimatePlanar(const int16_t *srcPlanar, uint32_t srcMask,
                                    uint32_t previewMask, uint32_t pointsPerCh,
                                    uint16_t maxPreviewPoints, uint16_t &outDecim,
                                    uint32_t &outPreviewPoints)
{
    const uint32_t effMask = srcMask & previewMask;
    const uint32_t chCount = popcount32(effMask);
    if (!chCount || !pointsPerCh || !maxPreviewPoints) {
        outDecim = 1u;
        outPreviewPoints = 0u;
        return {};
    }

    uint32_t decim = 1u;
    if (pointsPerCh > maxPreviewPoints) {
        decim = (pointsPerCh + maxPreviewPoints - 1u) / maxPreviewPoints;
        if (decim > 65535u) decim = 65535u;
    }
    const uint32_t outPts = (pointsPerCh + decim - 1u) / decim;
    outDecim = uint16_t(decim);
    outPreviewPoints = outPts;

    std::vector<int16_t> out(size_t(chCount) * outPts);
    uint32_t srcSlot = 0;
    uint32_t dstSlot = 0;
    for (uint32_t ch = 0; ch < WD6522_CHANNEL_COUNT; ++ch) {
        const uint32_t bit = 1u << ch;
        const bool inSrc = (srcMask & bit) != 0u;
        const bool inDst = (effMask & bit) != 0u;
        if (inSrc && inDst) {
            const int16_t *src = srcPlanar + size_t(srcSlot) * pointsPerCh;
            int16_t *dst = out.data() + size_t(dstSlot) * outPts;
            if (decim == 1u) {
                std::memcpy(dst, src, size_t(outPts) * sizeof(int16_t));
            } else {
                for (uint32_t i = 0; i < outPts; ++i) {
                    const uint32_t idx = std::min(pointsPerCh - 1u, i * decim);
                    dst[i] = src[idx];
                }
            }
            ++dstSlot;
        }
        if (inSrc) ++srcSlot;
    }
    return out;
}
} // namespace

LocalPcieBackend::LocalPcieBackend(WaveformModel *model, QObject *parent)
    : ScopeDeviceBackend(parent), m_model(model)
{
    QSettings settings;
    const QString saved = settings.value(QStringLiteral("local/storageRoot")).toString().trimmed();
    if (!saved.isEmpty()) {
        m_storageRoot = QDir::cleanPath(saved);
    } else {
        const QString docs = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
        const QString base = docs.isEmpty() ? QDir::homePath() : docs;
        m_storageRoot = QDir(base).filePath(QStringLiteral("WDScopeRecords"));
    }
    m_statusText = QStringLiteral("本机直连未初始化");
}

LocalPcieBackend::~LocalPcieBackend()
{
    disconnectFromDevice();
}

void LocalPcieBackend::setCustomBoardProbe(std::function<LocalBoardProbeResult()> probeFn)
{
    m_customProbe = std::move(probeFn);
}

void LocalPcieBackend::setLocalStorageRoot(const QString &dir)
{
    const QString clean = QDir::cleanPath(dir.trimmed());
    if (clean.isEmpty()) return;
    m_storageRoot = clean;
    QSettings().setValue(QStringLiteral("local/storageRoot"), m_storageRoot);
}

uint16_t LocalPcieBackend::nextSeq()
{
    ++m_seqCounter;
    if (m_seqCounter == 0u) ++m_seqCounter;
    return m_seqCounter;
}

void LocalPcieBackend::setState(ConnState s)
{
    if (m_state == s) return;
    m_state = s;
    emit connectionStateChanged(s);
    if (s == Connected) emit connected();
    else if (s == Disconnected) emit disconnected();
}

ILocalBoardDriver *LocalPcieBackend::activeBoard() const
{
    if (m_activeBoardIdx < 0 || m_activeBoardIdx >= int(m_boards.size())) return nullptr;
    return m_boards[size_t(m_activeBoardIdx)].get();
}

uint32_t LocalPcieBackend::availableBoardsMask() const
{
    uint32_t mask = 0u;
    for (const auto &b : m_boards) {
        if (b->boardId() == FRAME_BOARD_ID_WD6522) mask |= FRAME_BOARD_MASK_WD6522;
        else if (b->boardId() == FRAME_BOARD_ID_WD7104) mask |= FRAME_BOARD_MASK_WD7104;
    }
    return mask;
}

board_caps_t LocalPcieBackend::buildActiveBoardCaps() const
{
    board_caps_t caps{};
    if (auto *drv = activeBoard()) {
        drv->fillCaps(caps);
        caps.available_boards_mask = availableBoardsMask();
        if (m_boards.size() > 1u) caps.cap_flags |= FRAME_BOARD_CAP_BOARD_SWITCH;
    }
    return caps;
}

void LocalPcieBackend::initDefaultConfigForActiveBoard()
{
    QMutexLocker locker(&m_cfgMutex);
    m_cfg = LocalAcqConfig{};
    auto *drv = activeBoard();
    if (!drv) return;
    board_caps_t caps{};
    drv->fillCaps(caps);
    m_cfg.channelMask = 0x1u;
    const uint8_t defaultRange = (drv->boardId() == FRAME_BOARD_ID_WD7104)
        ? uint8_t(FRAME_RANGE_10V)
        : (caps.range_count > 0 ? caps.ranges[caps.range_count - 1].range_code : uint8_t(6));
    m_cfg.rangeCode.fill(defaultRange);
    m_cfg.sampleRateHz = (caps.rate_count > 0) ? caps.rates_hz[std::min<int>(caps.rate_count - 1, 3)] : 100000u;
    m_cfg.acqMode = 1u;
    m_cfg.sampleLenUnits = 4u;
    m_uploadMask = 0x1u;
    m_previewMask = 0x1u;
}

void LocalPcieBackend::rescanLocalBoards()
{
    disconnectFromDevice();
    connectToDevice(QHostAddress::LocalHost, 0);
}

void LocalPcieBackend::connectToDevice(const QHostAddress &, quint16)
{
    stopWorkerLocked();
    for (auto &b : m_boards) b->close();
    m_boards.clear();
    m_activeBoardIdx = -1;

    setState(Connecting);

    LocalBoardProbeResult probed = m_customProbe ? m_customProbe() : probeLocalPcieBoards();
    m_probeDiagnostics = probed.diagnostics;
    m_boards = std::move(probed.boards);

    if (m_boards.empty()) {
        m_statusText = QStringLiteral("未检测到本地采集卡（离线回放/分析模式）");
        setState(Disconnected);
        return;
    }

    // 默认优先选择高速 4 路（如存在），或第一张检测到的板卡
    m_activeBoardIdx = 0;
    for (int i = 0; i < int(m_boards.size()); ++i) {
        if (m_boards[size_t(i)]->boardId() == FRAME_BOARD_ID_WD7104) {
            m_activeBoardIdx = i;
            break;
        }
    }
    initDefaultConfigForActiveBoard();

    QStringList names;
    for (const auto &b : m_boards) {
        board_caps_t c{};
        b->fillCaps(c);
        names.append(b->boardId() == FRAME_BOARD_ID_WD7104
            ? QStringLiteral("高速 4 路")
            : QStringLiteral("低速 %1 路").arg(c.analog_channels));
    }
    m_statusText = QStringLiteral("本机直连已就绪（%1）").arg(names.join(QStringLiteral(" + ")));
    setState(Connected);
}

void LocalPcieBackend::disconnectFromDevice()
{
    stopWorkerLocked();
    for (auto &b : m_boards) b->close();
    m_boards.clear();
    m_activeBoardIdx = -1;
    m_statusText = QStringLiteral("本机直连已断开");
    setState(Disconnected);
}

bool LocalPcieBackend::supportsHardwareCoupling() const
{
    auto *drv = activeBoard();
    if (!drv) return false;
    board_caps_t caps{};
    drv->fillCaps(caps);
    return (caps.cap_flags & FRAME_BOARD_CAP_ACDC_COUPLING) != 0u;
}

void LocalPcieBackend::postStatusResponse(uint8_t cmd, uint16_t seq, int32_t status)
{
    QMetaObject::invokeMethod(this, [this, cmd, seq, status]() {
        if (status == FRAME_STATUS_OK) {
            QByteArray payload(int(sizeof(status_resp_t)), '\0');
            payload[0] = char(cmd);
            qToLittleEndian<qint32>(status, reinterpret_cast<uchar *>(payload.data() + 1));
            emit commandResponse(cmd, seq, payload);
        } else {
            emit commandFailed(seq, status);
        }
    }, Qt::QueuedConnection);
}

void LocalPcieBackend::sendQueryDeviceInfo()
{
    auto *drv = activeBoard();
    if (!drv) return;
    board_caps_t caps = buildActiveBoardCaps();
    device_info_t info{};
    info.card_range = caps.card_range;
    info.analog_channels = caps.analog_channels;
    for (uint8_t i = 0; i < caps.range_count && i < 16u; ++i) {
        info.range_mask |= uint16_t(1u << i);
    }
    QMetaObject::invokeMethod(this, [this, info]() {
        emit deviceInfoResponded(info);
    }, Qt::QueuedConnection);
}

void LocalPcieBackend::sendQueryTriggerOptions()
{
    QMetaObject::invokeMethod(this, [this]() {
        emit triggerOptionsChanged();
    }, Qt::QueuedConnection);
}

uint16_t LocalPcieBackend::sendQueryBoardCaps()
{
    const uint16_t seq = nextSeq();
    if (!activeBoard()) {
        postStatusResponse(CMD_QUERY_BOARD_CAPS, seq, FRAME_STATUS_BAD_STATE);
        return seq;
    }
    const board_caps_t caps = buildActiveBoardCaps();
    QMetaObject::invokeMethod(this, [this, seq, caps]() {
        emit boardCapsResponded(caps);
        QByteArray payload(reinterpret_cast<const char *>(&caps), int(sizeof(caps)));
        emit commandResponse(CMD_QUERY_BOARD_CAPS, seq, payload);
    }, Qt::QueuedConnection);
    return seq;
}

uint16_t LocalPcieBackend::sendSelectBoard(uint16_t boardId)
{
    const uint16_t seq = nextSeq();
    if (m_running.load()) {
        postStatusResponse(CMD_SELECT_BOARD, seq, FRAME_STATUS_BAD_STATE);
        return seq;
    }
    int targetIdx = -1;
    for (int i = 0; i < int(m_boards.size()); ++i) {
        if (m_boards[size_t(i)]->boardId() == boardId) {
            targetIdx = i;
            break;
        }
    }
    if (targetIdx < 0) {
        postStatusResponse(CMD_SELECT_BOARD, seq, FRAME_STATUS_UNSUPPORTED);
        return seq;
    }
    if (targetIdx != m_activeBoardIdx) {
        if (auto *oldDrv = activeBoard()) oldDrv->park();
        m_activeBoardIdx = targetIdx;
        initDefaultConfigForActiveBoard();
    }
    const board_caps_t caps = buildActiveBoardCaps();
    QMetaObject::invokeMethod(this, [this, seq, caps]() {
        emit boardCapsResponded(caps);
        QByteArray payload(reinterpret_cast<const char *>(&caps), int(sizeof(caps)));
        emit commandResponse(CMD_SELECT_BOARD, seq, payload);
    }, Qt::QueuedConnection);
    return seq;
}

uint16_t LocalPcieBackend::sendSaveDefaultCfg()
{
    const uint16_t seq = nextSeq();
    postStatusResponse(CMD_SAVE_DEFAULT_CFG, seq, FRAME_STATUS_OK);
    return seq;
}

uint16_t LocalPcieBackend::sendQueryActiveCfg()
{
    const uint16_t seq = nextSeq();
    auto *drv = activeBoard();
    if (!drv) {
        postStatusResponse(CMD_QUERY_ACTIVE_CFG, seq, FRAME_STATUS_BAD_STATE);
        return seq;
    }
    active_cfg_resp_t resp{};
    {
        QMutexLocker locker(&m_cfgMutex);
        resp.board_id = drv->boardId();
        resp.default_board_id = drv->boardId();
        resp.acq_mode = m_cfg.acqMode;
        resp.flags = m_running.load() ? FRAME_ACTIVE_FLAG_RUNNING : 0u;
        resp.trg_mode = m_cfg.trgMode;
        resp.trg_ch = m_cfg.trgCh;
        resp.trg_edge = m_cfg.trgEdge;
        resp.sample_rate_hz = m_cfg.sampleRateHz;
        resp.sample_len_k = m_cfg.sampleLenUnits;
        resp.post_trg_k = m_cfg.postTrgUnits;
        resp.trg_level_uv = m_cfg.trgLevelUv;
        resp.channel_mask = m_cfg.channelMask;
        resp.ac_mask = m_cfg.acMask;
        resp.gnd_mask = m_cfg.gndMask;
        resp.imp_50ohm_mask = m_cfg.imp50OhmMask;
        resp.pulse_bot_01us = m_cfg.pulseBot01Us;
        resp.pulse_top_01us = m_cfg.pulseTop01Us;
        resp.active_record_id = m_activeRecordId.load();
        std::memcpy(resp.range_code, m_cfg.rangeCode.data(), WD6522_CHANNEL_COUNT);
    }
    QMetaObject::invokeMethod(this, [this, seq, resp]() {
        emit activeCfgResponded(resp);
        QByteArray payload(reinterpret_cast<const char *>(&resp), int(sizeof(resp)));
        emit commandResponse(CMD_QUERY_ACTIVE_CFG, seq, payload);
    }, Qt::QueuedConnection);
    return seq;
}

uint16_t LocalPcieBackend::sendSetChCfg(const ch_cfg_t &cfg)
{
    const uint16_t seq = nextSeq();
    if (!activeBoard() || !cfg.enable_mask) {
        postStatusResponse(CMD_SET_CH_CFG, seq, FRAME_STATUS_BAD_PARAM);
        return seq;
    }
    {
        QMutexLocker locker(&m_cfgMutex);
        m_cfg.channelMask = cfg.enable_mask;
        std::memcpy(m_cfg.rangeCode.data(), cfg.range_code, WD6522_CHANNEL_COUNT);
    }
    postStatusResponse(CMD_SET_CH_CFG, seq, FRAME_STATUS_OK);
    return seq;
}

uint16_t LocalPcieBackend::sendSetChFrontend(const ch_frontend_cfg_t &cfg)
{
    const uint16_t seq = nextSeq();
    auto *drv = activeBoard();
    if (!drv) {
        postStatusResponse(CMD_SET_CH_FRONTEND, seq, FRAME_STATUS_BAD_STATE);
        return seq;
    }
    int st = FRAME_STATUS_OK;
    {
        QMutexLocker locker(&m_cfgMutex);
        st = drv->validateFrontend(m_cfg.channelMask, m_cfg.rangeCode.data(),
                                   cfg.ac_mask, cfg.gnd_mask, cfg.imp_50ohm_mask);
        if (st == FRAME_STATUS_OK) {
            m_cfg.acMask = cfg.ac_mask;
            m_cfg.gndMask = cfg.gnd_mask;
            m_cfg.imp50OhmMask = cfg.imp_50ohm_mask;
        }
    }
    postStatusResponse(CMD_SET_CH_FRONTEND, seq, st);
    return seq;
}

uint16_t LocalPcieBackend::sendSetChCoupling(uint32_t acMask)
{
    const uint16_t seq = nextSeq();
    auto *drv = activeBoard();
    if (!drv) {
        postStatusResponse(CMD_SET_CH_COUPLING, seq, FRAME_STATUS_BAD_STATE);
        return seq;
    }
    int st = FRAME_STATUS_OK;
    {
        QMutexLocker locker(&m_cfgMutex);
        st = drv->validateFrontend(m_cfg.channelMask, m_cfg.rangeCode.data(),
                                   acMask, 0u, m_cfg.imp50OhmMask);
        if (st == FRAME_STATUS_OK) m_cfg.acMask = acMask;
    }
    postStatusResponse(CMD_SET_CH_COUPLING, seq, st);
    return seq;
}

uint16_t LocalPcieBackend::sendSetSampleRateHz(uint32_t sampleRateHz)
{
    const uint16_t seq = nextSeq();
    auto *drv = activeBoard();
    if (!drv || !drv->isRateSupported(sampleRateHz)) {
        postStatusResponse(CMD_SET_SAMPLE_RATE_HZ, seq, FRAME_STATUS_UNSUPPORTED);
        return seq;
    }
    {
        QMutexLocker locker(&m_cfgMutex);
        m_cfg.sampleRateHz = sampleRateHz;
    }
    postStatusResponse(CMD_SET_SAMPLE_RATE_HZ, seq, FRAME_STATUS_OK);
    return seq;
}

uint16_t LocalPcieBackend::sendModuleCfg(const module_cfg_t &cfg, bool triggerEvents)
{
    const uint16_t seq = nextSeq();
    auto *drv = activeBoard();
    if (!drv) {
        postStatusResponse(CMD_SET_MODULE_CFG, seq, FRAME_STATUS_BAD_STATE);
        return seq;
    }
    {
        QMutexLocker locker(&m_cfgMutex);
        m_cfg.acqMode = cfg.acq_mode;
        if (drv->boardId() == FRAME_BOARD_ID_WD6522) {
            const uint32_t hz = clkMaskToRateHz(cfg.clk_mask);
            if (hz > 0u && drv->isRateSupported(hz)) m_cfg.sampleRateHz = hz;
        }
        m_cfg.sampleLenUnits = cfg.sample_len_k;
        m_cfg.postTrgUnits   = cfg.post_trg_k;
        m_cfg.trgMode        = cfg.trg_mode;
        m_cfg.trgCh          = cfg.trg_ch;
        m_cfg.trgEdge        = cfg.trg_edge;
        m_cfg.trgLevelUv     = cfg.trg_level_uv;
        m_triggerEventsEnabled = triggerEvents;
    }
    postStatusResponse(CMD_SET_MODULE_CFG, seq, FRAME_STATUS_OK);
    return seq;
}

uint16_t LocalPcieBackend::sendSetTrigExt(const trig_ext_cfg_t &cfg)
{
    const uint16_t seq = nextSeq();
    {
        QMutexLocker locker(&m_cfgMutex);
        m_cfg.pulseBot01Us = cfg.pulse_bot_01us;
        m_cfg.pulseTop01Us = cfg.pulse_top_01us;
    }
    postStatusResponse(CMD_SET_TRIG_EXT, seq, FRAME_STATUS_OK);
    return seq;
}

uint16_t LocalPcieBackend::sendSetUploadMask(uint32_t chMask)
{
    const uint16_t seq = nextSeq();
    {
        QMutexLocker locker(&m_cfgMutex);
        m_uploadMask = chMask;
    }
    postStatusResponse(CMD_SET_UPLOAD_MASK, seq, FRAME_STATUS_OK);
    return seq;
}

uint16_t LocalPcieBackend::sendSetSmbPreview(uint32_t previewMask, uint16_t intervalMs, uint16_t maxPoints)
{
    const uint16_t seq = nextSeq();
    {
        QMutexLocker locker(&m_cfgMutex);
        m_previewMask = previewMask;
        m_previewIntervalMs = std::max<uint16_t>(20u, intervalMs);
        m_previewMaxPoints = std::max<uint16_t>(256u, maxPoints);
    }
    postStatusResponse(CMD_SET_SMB_PREVIEW, seq, FRAME_STATUS_OK);
    return seq;
}

uint16_t LocalPcieBackend::sendSaveData(const save_cfg_t &cfg)
{
    const uint16_t seq = nextSeq();
    {
        QMutexLocker locker(&m_cfgMutex);
        m_saveMode = cfg.enable;
    }
    postStatusResponse(CMD_SAVE_DATA, seq, FRAME_STATUS_OK);
    return seq;
}

LocalRecordOpenConfig LocalPcieBackend::buildRecorderConfig(uint8_t saveMode) const
{
    QMutexLocker locker(&m_cfgMutex);
    LocalRecordOpenConfig rc;
    auto *drv = activeBoard();
    rc.rootDir = m_storageRoot;
    rc.boardModel = drv ? drv->boardModelName() : QStringLiteral("WD6522");
    rc.acqMode = m_cfg.acqMode;
    rc.triggerRun = (saveMode == FRAME_SAVE_SMB_TRIGGER_RUN);
    rc.sampleRateHz = m_cfg.sampleRateHz;
    rc.channelMask = m_cfg.channelMask;
    rc.cardRange = drv ? drv->cardRange() : 0u;
    rc.configuredPointsPerCh = (m_cfg.acqMode == 0)
        ? uint64_t(m_cfg.sampleLenUnits) * FRAME_CAPTURE_UNIT_POINTS : 0u;

    for (uint32_t ch = 0; ch < WD6522_CHANNEL_COUNT; ++ch) {
        const uint32_t bit = 1u << ch;
        if (!(m_cfg.channelMask & bit)) continue;
        LocalRecordChannelMeta cm;
        cm.ch = uint8_t(ch);
        cm.name = QStringLiteral("CH%1").arg(ch);
        cm.rangeCode = m_cfg.rangeCode[ch];
        cm.rangeV = drv ? drv->channelNominalV(cm.rangeCode) : 10.0;
        cm.scaleVPerLsb = drv ? drv->channelScaleVPerLsb(ch, cm.rangeCode) : (12.0 / 32768.0);
        cm.coupling = (m_cfg.gndMask & bit) ? QStringLiteral("GND")
            : ((m_cfg.acMask & bit) ? QStringLiteral("AC") : QStringLiteral("DC"));
        cm.impedanceOhm = (m_cfg.imp50OhmMask & bit) ? 50u : 1000000u;
        rc.channels.push_back(std::move(cm));
    }

    if (m_cfg.acqMode == 0) {
        rc.hasTrigger = true;
        rc.trigMode = m_cfg.trgMode;
        rc.trigChannel = m_cfg.trgCh;
        rc.trigEdge = m_cfg.trgEdge;
        rc.trigLevelUv = m_cfg.trgLevelUv;
        const int64_t totalPts = int64_t(m_cfg.sampleLenUnits) * FRAME_CAPTURE_UNIT_POINTS;
        const int64_t postPts  = int64_t(m_cfg.postTrgUnits) * FRAME_CAPTURE_UNIT_POINTS;
        const int64_t trigPt   = std::max<int64_t>(0, std::min<int64_t>(totalPts, -postPts));
        rc.triggerPoint = uint64_t(trigPt);
    }
    return rc;
}

uint16_t LocalPcieBackend::sendStartAcq(bool force)
{
    const uint16_t seq = nextSeq();
    auto *drv = activeBoard();
    if (!drv || m_state != Connected) {
        postStatusResponse(CMD_START_ACQ, seq, FRAME_STATUS_BAD_STATE);
        return seq;
    }

    stopWorkerLocked();

    LocalAcqConfig cfgCopy;
    uint8_t saveModeCopy = FRAME_SAVE_OFF;
    {
        QMutexLocker locker(&m_cfgMutex);
        cfgCopy = m_cfg;
        saveModeCopy = m_saveMode;
    }

    const int cfgRc = drv->configure(cfgCopy, force);
    if (cfgRc != FRAME_STATUS_OK) {
        postStatusResponse(CMD_START_ACQ, seq, cfgRc);
        return seq;
    }

    uint64_t recordId = 0u;
    if (saveModeCopy == FRAME_SAVE_SMB_SEGMENT || saveModeCopy == FRAME_SAVE_SMB_TRIGGER_RUN) {
        QString recErr;
        if (!m_recorder.open(buildRecorderConfig(saveModeCopy), &recErr)) {
            emit errorOccurred(recErr);
            postStatusResponse(CMD_START_ACQ, seq, FRAME_STATUS_IO_ERROR);
            return seq;
        }
        recordId = m_recorder.recordId();
    }

    m_activeRecordId.store(recordId);
    m_stopRequested.store(false);
    m_softTriggerRequested.store(false);
    m_forceTriggerRequested.store(force);
    m_running.store(true);
    m_sessionEpoch.fetch_add(1u);

    m_worker = std::thread(&LocalPcieBackend::acquisitionWorkerLoop, this, force, recordId, saveModeCopy);

    QMetaObject::invokeMethod(this, [this, seq, recordId]() {
        QByteArray payload(int(sizeof(record_ref_t)), '\0');
        qToLittleEndian<quint64>(recordId, reinterpret_cast<uchar *>(payload.data()));
        emit startAcqResponded(recordId);
        emit commandResponse(CMD_START_ACQ, seq, payload);
    }, Qt::QueuedConnection);
    return seq;
}

uint16_t LocalPcieBackend::sendStopAcq()
{
    const uint16_t seq = nextSeq();
    stopWorkerLocked();
    postStatusResponse(CMD_STOP_ACQ, seq, FRAME_STATUS_OK);
    return seq;
}

uint16_t LocalPcieBackend::sendSoftTrigger()
{
    const uint16_t seq = nextSeq();
    m_softTriggerRequested.store(true);
    postStatusResponse(CMD_SOFT_TRIGGER, seq, FRAME_STATUS_OK);
    return seq;
}

uint16_t LocalPcieBackend::sendForceTrigger(quint32)
{
    const uint16_t seq = nextSeq();
    m_forceTriggerRequested.store(true);
    postStatusResponse(CMD_FORCE_TRIGGER, seq, FRAME_STATUS_OK);
    return seq;
}

uint16_t LocalPcieBackend::sendDeleteRecord(uint64_t recordId)
{
    const uint16_t seq = nextSeq();
    if (!recordId || (m_running.load() && m_activeRecordId.load() == recordId)) {
        postStatusResponse(CMD_DELETE_DATA, seq, FRAME_STATUS_BAD_STATE);
        return seq;
    }
    const QString targetDir = QDir(m_storageRoot).filePath(QString::number(recordId));
    QDir d(targetDir);
    if (!d.exists()) {
        postStatusResponse(CMD_DELETE_DATA, seq, FRAME_STATUS_NO_RECORD);
        return seq;
    }
    const bool ok = d.removeRecursively();
    postStatusResponse(CMD_DELETE_DATA, seq, ok ? FRAME_STATUS_OK : FRAME_STATUS_IO_ERROR);
    return seq;
}

void LocalPcieBackend::stopWorkerLocked()
{
    m_stopRequested.store(true);
    m_sessionEpoch.fetch_add(1u);
    if (m_worker.joinable()) {
        m_worker.join();
    }
    if (auto *drv = activeBoard()) drv->stop();
    if (m_recorder.isOpen()) m_recorder.finish(FRAME_STATUS_OK, 0u);
    m_running.store(false);
    m_activeRecordId.store(0u);
}

void LocalPcieBackend::deliverPlanarToModel(uint32_t chMask, uint64_t firstPoint, uint64_t totalPoints,
                                            std::vector<int16_t> &&planar, uint32_t pointsPerCh,
                                            bool isPreview, uint16_t decim, uint8_t previewFlags,
                                            uint8_t triggerEvent, uint64_t sessionEpoch)
{
    if (!chMask || !pointsPerCh) return;
    auto sharedBuf = std::make_shared<std::vector<int16_t>>(std::move(planar));
    QMetaObject::invokeMethod(this, [this, chMask, firstPoint, totalPoints, sharedBuf, pointsPerCh,
                                     isPreview, decim, previewFlags, triggerEvent, sessionEpoch]() {
        if (sessionEpoch != m_sessionEpoch.load()) return;
        if (isPreview ? !m_previewEnabled.load() : !m_waveformEnabled.load()) return;

        const bool resetRound = isPreview && ((previewFlags & FRAME_PREVIEW_FLAG_ROUND_START) != 0u);
        if (m_model) {
            uint32_t slot = 0;
            for (uint32_t ch = 0; ch < WD6522_CHANNEL_COUNT; ++ch) {
                if (!(chMask & (1u << ch))) continue;
                if (auto *ring = m_model->ensureChannelRing(int(ch))) {
                    if (resetRound) ring->clear();
                    ring->writeAt(sharedBuf->data() + size_t(slot) * pointsPerCh,
                                  pointsPerCh, firstPoint);
                }
                ++slot;
            }
        }
        m_totalPackets.fetch_add(1u);
        if (isPreview) {
            emit previewDataArrived(chMask, firstPoint, totalPoints, decim,
                                    uint16_t(pointsPerCh), previewFlags, triggerEvent);
        } else {
            emit uploadArrived(chMask, firstPoint, totalPoints, uint16_t(pointsPerCh));
        }
    }, Qt::QueuedConnection);
}

void LocalPcieBackend::acquisitionWorkerLoop(bool forceOnStart, uint64_t recordId, uint8_t saveMode)
{
    auto *drv = activeBoard();
    if (!drv) return;

    const uint64_t epoch = m_sessionEpoch.load();
    LocalAcqConfig cfg;
    uint32_t uploadMask = 0;
    uint32_t previewMask = 0;
    uint16_t previewIntervalMs = 50u;
    uint16_t previewMaxPoints = 8192u;
    bool emitTriggerEvents = false;
    {
        QMutexLocker locker(&m_cfgMutex);
        cfg = m_cfg;
        uploadMask = m_uploadMask;
        previewMask = m_previewMask;
        previewIntervalMs = m_previewIntervalMs;
        previewMaxPoints = m_previewMaxPoints;
        emitTriggerEvents = m_triggerEventsEnabled;
    }

    const bool recording = (saveMode == FRAME_SAVE_SMB_SEGMENT || saveMode == FRAME_SAVE_SMB_TRIGGER_RUN);
    const bool repeatTriggerRecord = (saveMode == FRAME_SAVE_SMB_TRIGGER_RUN);

    // ========================================================================
    // 1. 连续流模式（示波连续流 / 本地连续 v2 录盘）
    // ========================================================================
    if (cfg.acqMode == 1u) {
        if (drv->arm(cfg) != FRAME_STATUS_OK) {
            QMetaObject::invokeMethod(this, [this]() {
                emit errorOccurred(QStringLiteral("启动本地连续采集失败"));
            }, Qt::QueuedConnection);
            m_running.store(false);
            return;
        }

        const uint32_t blockCap = std::max<uint32_t>(4096u, std::min<uint32_t>(65536u, cfg.sampleRateHz / 20u));
        uint64_t totalAcquiredPts = 0u;
        uint64_t previewPointCursor = 0u;
        const int64_t recStartMono = nowMonoNs();
        int64_t lastPreviewMono = 0;
        int64_t lastStatsMono = recStartMono;
        uint64_t lastStatsBytes = 0u;
        uint32_t fifoHwmPermille = 0u;
        uint32_t fifoOverflows = 0u;

        while (!m_stopRequested.load()) {
            std::vector<int16_t> planar;
            uint32_t gotPts = 0u;
            uint32_t fifoAvail = 0u;
            uint32_t fifoCap = 1u;
            const int rc = drv->readContinuousFifoPlanar(cfg, blockCap, planar, gotPts, fifoAvail, fifoCap);
            if (rc != FRAME_STATUS_OK) {
                QMetaObject::invokeMethod(this, [this]() {
                    emit errorOccurred(QStringLiteral("本地 PCIe FIFO 读取异常，已停止采集"));
                }, Qt::QueuedConnection);
                break;
            }
            if (gotPts == 0u) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                continue;
            }

            if (fifoCap > 0u) {
                const uint32_t permille = uint32_t(std::min<uint64_t>(1000u, uint64_t(fifoAvail) * 1000u / fifoCap));
                if (permille > fifoHwmPermille) fifoHwmPermille = permille;
                if (permille >= 960u) ++fifoOverflows;
            }

            const int64_t mono = nowMonoNs();
            const int64_t tai  = nowTaiNs();
            const uint64_t blockFirst = totalAcquiredPts;
            totalAcquiredPts += gotPts;

            // 同步更新动态 uploadMask
            {
                QMutexLocker locker(&m_cfgMutex);
                uploadMask = m_uploadMask;
                previewMask = m_previewMask;
                previewIntervalMs = m_previewIntervalMs;
                previewMaxPoints = m_previewMaxPoints;
            }

            if (recording) {
                // 节流预览快照
                if (m_previewEnabled.load() && previewMask &&
                    (mono - lastPreviewMono) >= int64_t(previewIntervalMs) * 1000000LL) {
                    lastPreviewMono = mono;
                    uint16_t decim = 1u;
                    uint32_t pvPts = 0u;
                    auto pvBuf = decimatePlanar(planar.data(), cfg.channelMask, previewMask,
                                                gotPts, previewMaxPoints, decim, pvPts);
                    if (pvPts > 0u) {
                        const uint32_t effMask = cfg.channelMask & previewMask;
                        deliverPlanarToModel(effMask, previewPointCursor, totalAcquiredPts,
                                             std::move(pvBuf), pvPts, true, decim,
                                             FRAME_PREVIEW_FLAG_CONTINUOUS, 0u, epoch);
                        previewPointCursor += pvPts;
                    }
                }

                // 零阻塞压入异步 v2 录盘线程
                if (!m_recorder.pushBlock(std::move(planar), gotPts, tai, mono)) {
                    QMetaObject::invokeMethod(this, [this]() {
                        emit errorOccurred(QStringLiteral("本地 v2 录盘写盘失败"));
                    }, Qt::QueuedConnection);
                    break;
                }

                if ((mono - lastStatsMono) >= 1000000000LL) {
                    const double dt = double(mono - lastStatsMono) * 1e-9;
                    const auto snap = m_recorder.stats();
                    const uint64_t dBytes = snap.writtenBytes >= lastStatsBytes
                        ? (snap.writtenBytes - lastStatsBytes) : 0u;
                    record_stats_t st{};
                    st.record_id = recordId;
                    st.written_bytes = snap.writtenBytes;
                    st.written_points = snap.writtenPoints;
                    st.write_kbps = dt > 0.01 ? uint32_t(double(dBytes) / (dt * 1000.0)) : 0u;
                    st.elapsed_ms = uint32_t(std::max<int64_t>(0, (mono - recStartMono) / 1000000LL));
                    st.fifo_hwm_permille = fifoHwmPermille;
                    st.fifo_overflows = fifoOverflows;
                    st.ring_stalls = snap.queueStalls;
                    st.flags = FRAME_REC_STAT_FLAG_OVW_ACTIVE;
                    if (fifoHwmPermille >= 750u) st.flags |= FRAME_REC_STAT_FLAG_FIFO_HIGH;
                    if (fifoOverflows > 0u) st.flags |= FRAME_REC_STAT_FLAG_FIFO_OVERFLOW;
                    if (snap.queueStalls > 0u) st.flags |= FRAME_REC_STAT_FLAG_RING_STALL;
                    lastStatsMono = mono;
                    lastStatsBytes = snap.writtenBytes;
                    fifoHwmPermille = 0u;
                    QMetaObject::invokeMethod(this, [this, st]() {
                        emit recordStatsReceived(st);
                    }, Qt::QueuedConnection);
                }
            } else {
                // 示波连续流直推 WaveformModel（按 <= 32768 点切片，匹配 uint16_t pointCount）
                const uint32_t effMask = cfg.channelMask & uploadMask;
                if (effMask && m_waveformEnabled.load()) {
                    const auto masked = (effMask == cfg.channelMask)
                        ? std::move(planar)
                        : extractMaskedPlanar(planar.data(), cfg.channelMask, effMask, gotPts);
                    const uint32_t chCount = popcount32(effMask);
                    constexpr uint32_t kMaxChunk = 32768u;
                    for (uint32_t off = 0; off < gotPts; off += kMaxChunk) {
                        const uint32_t chunk = std::min(kMaxChunk, gotPts - off);
                        std::vector<int16_t> slice(size_t(chCount) * chunk);
                        for (uint32_t s = 0; s < chCount; ++s) {
                            std::memcpy(slice.data() + size_t(s) * chunk,
                                        masked.data() + size_t(s) * gotPts + off,
                                        size_t(chunk) * sizeof(int16_t));
                        }
                        deliverPlanarToModel(effMask, blockFirst + off, totalAcquiredPts,
                                             std::move(slice), chunk, false, 1u, 0u, 0u, epoch);
                    }
                }
            }
        }

        drv->stop();
        if (m_recorder.isOpen()) m_recorder.finish(FRAME_STATUS_OK, 0u);
        m_running.store(false);
        return;
    }

    // ========================================================================
    // 2. 定长触发模式（单次 / 重复示波 / 单次定长录盘 / 模式 3 多轮重复触发录盘）
    // ========================================================================
    bool firstRound = true;
    while (!m_stopRequested.load()) {
        if (!firstRound) {
            if (drv->configure(cfg, false) != FRAME_STATUS_OK) break;
        }
        if (drv->arm(cfg) != FRAME_STATUS_OK) {
            QMetaObject::invokeMethod(this, [this]() {
                emit errorOccurred(QStringLiteral("本地定长触发使能失败"));
            }, Qt::QueuedConnection);
            break;
        }

        const uint32_t armId = m_armIdCounter.fetch_add(1u) + 1u;
        if (emitTriggerEvents) {
            QMetaObject::invokeMethod(this, [this, armId]() {
                emit triggerEventReceived(armId, FRAME_TRIGGER_EVENT_ARMED);
            }, Qt::QueuedConnection);
        }

        uint8_t trigEvent = (cfg.trgMode == FRAME_TRIGGER_SOFTWARE)
            ? FRAME_TRIGGER_EVENT_SOFTWARE : FRAME_TRIGGER_EVENT_EDGE;
        bool forcedThisRound = (firstRound && forceOnStart);
        bool triggeredSoft = false;

        if (forcedThisRound) {
            trigEvent = FRAME_TRIGGER_EVENT_FORCED;
            (void)drv->softTrigger();
            triggeredSoft = true;
        }

        // 轮询采样完成标志（bit1 == 采样结束；AUTO 模式超时自动补采）
        const int64_t armMono = nowMonoNs();
        bool done = false;
        while (!m_stopRequested.load()) {
            if (!triggeredSoft && m_forceTriggerRequested.exchange(false)) {
                trigEvent = FRAME_TRIGGER_EVENT_FORCED;
                (void)drv->softTrigger();
                triggeredSoft = true;
            } else if (!triggeredSoft && m_softTriggerRequested.exchange(false)) {
                trigEvent = FRAME_TRIGGER_EVENT_SOFTWARE;
                (void)drv->softTrigger();
                triggeredSoft = true;
            } else if (!triggeredSoft && cfg.trgMode == FRAME_TRIGGER_AUTO &&
                       (nowMonoNs() - armMono) >= int64_t(FRAME_TRIGGER_AUTO_TIMEOUT_MS) * 1000000LL) {
                trigEvent = FRAME_TRIGGER_EVENT_AUTO;
                (void)drv->softTrigger();
                triggeredSoft = true;
            }

            uint8_t st = 0;
            if (drv->pollFiniteStatus(st) != FRAME_STATUS_OK) break;
            if ((st & 0x02u) != 0u) {
                done = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        if (!done || m_stopRequested.load()) break;

        std::vector<int16_t> planar;
        uint32_t gotPts = 0u;
        if (drv->readFinitePlanar(cfg, planar, gotPts) != FRAME_STATUS_OK || gotPts == 0u) {
            QMetaObject::invokeMethod(this, [this]() {
                emit errorOccurred(QStringLiteral("读取本地定长波形失败"));
            }, Qt::QueuedConnection);
            break;
        }

        if (emitTriggerEvents) {
            QMetaObject::invokeMethod(this, [this, armId, trigEvent]() {
                emit triggerEventReceived(armId, trigEvent);
            }, Qt::QueuedConnection);
        }

        const int64_t tai = nowTaiNs();
        const int64_t mono = nowMonoNs();

        if (repeatTriggerRecord) {
            uint32_t roundIdx = 0u;
            QString roundErr;
            if (!m_recorder.writeTriggerRound(planar.data(), gotPts, trigEvent, tai, mono, &roundIdx, &roundErr)) {
                QMetaObject::invokeMethod(this, [this, roundErr]() {
                    emit errorOccurred(roundErr);
                }, Qt::QueuedConnection);
                break;
            }
            if (m_previewEnabled.load() && previewMask) {
                uint16_t decim = 1u;
                uint32_t pvPts = 0u;
                auto pvBuf = decimatePlanar(planar.data(), cfg.channelMask, previewMask,
                                            gotPts, previewMaxPoints, decim, pvPts);
                if (pvPts > 0u) {
                    deliverPlanarToModel(cfg.channelMask & previewMask, 0u, gotPts,
                                         std::move(pvBuf), pvPts, true, decim,
                                         FRAME_PREVIEW_FLAG_ROUND_START | FRAME_PREVIEW_FLAG_ROUND_END,
                                         trigEvent, epoch);
                }
            }
            QMetaObject::invokeMethod(this, [this, recordId, roundIdx]() {
                emit triggerRoundPublished(recordId, roundIdx);
            }, Qt::QueuedConnection);
            firstRound = false;
            continue;
        }

        if (recording) {
            // 单次定长录盘
            if (m_previewEnabled.load() && previewMask) {
                uint16_t decim = 1u;
                uint32_t pvPts = 0u;
                auto pvBuf = decimatePlanar(planar.data(), cfg.channelMask, previewMask,
                                            gotPts, previewMaxPoints, decim, pvPts);
                if (pvPts > 0u) {
                    deliverPlanarToModel(cfg.channelMask & previewMask, 0u, gotPts,
                                         std::move(pvBuf), pvPts, true, decim,
                                         FRAME_PREVIEW_FLAG_ROUND_START | FRAME_PREVIEW_FLAG_ROUND_END,
                                         trigEvent, epoch);
                }
            }
            m_recorder.pushBlock(std::move(planar), gotPts, tai, mono);
            m_recorder.finish(FRAME_STATUS_OK, trigEvent);
            QMetaObject::invokeMethod(this, [this, recordId]() {
                emit triggeredAcqCompleted(recordId);
            }, Qt::QueuedConnection);
            break;
        }

        // 示波模式单次/重复触发直推 WaveformModel
        const uint32_t effMask = cfg.channelMask & uploadMask;
        if (effMask && m_waveformEnabled.load()) {
            const auto masked = (effMask == cfg.channelMask)
                ? std::move(planar)
                : extractMaskedPlanar(planar.data(), cfg.channelMask, effMask, gotPts);
            const uint32_t chCount = popcount32(effMask);
            constexpr uint32_t kMaxChunk = 32768u;
            for (uint32_t off = 0; off < gotPts; off += kMaxChunk) {
                const uint32_t chunk = std::min(kMaxChunk, gotPts - off);
                std::vector<int16_t> slice(size_t(chCount) * chunk);
                for (uint32_t s = 0; s < chCount; ++s) {
                    std::memcpy(slice.data() + size_t(s) * chunk,
                                masked.data() + size_t(s) * gotPts + off,
                                size_t(chunk) * sizeof(int16_t));
                }
                deliverPlanarToModel(effMask, off, gotPts, std::move(slice),
                                     chunk, false, 1u, 0u, 0u, epoch);
            }
        }
        QMetaObject::invokeMethod(this, [this]() {
            emit triggeredAcqCompleted(0u);
        }, Qt::QueuedConnection);
        break;
    }

    drv->stop();
    if (m_recorder.isOpen()) m_recorder.finish(FRAME_STATUS_OK, 0u);
    m_running.store(false);
}
