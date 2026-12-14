#ifndef PROTOCOL_DECODE_CONTROLLER_H
#define PROTOCOL_DECODE_CONTROLLER_H

#include "bus_protocol_decoders.h"
#include "serial_decoder.h"
#include "spi_decoder.h"

#include <QFutureWatcher>
#include <QObject>
#include <QSet>
#include <QTimer>
#include <array>
#include <atomic>
#include <functional>
#include <memory>

class PlotArea;
class ProtocolDockWidget;
class ProtocolPanel;
class WaveformModel;
class WaveformWidget;

class ProtocolDecodeController : public QObject
{
    Q_OBJECT
public:
    struct Host {
        std::function<bool()> isLivePage;
        std::function<WaveformModel *()> liveModel;
        std::function<WaveformModel *()> replayModel;
        std::function<WaveformModel *()> currentModel;
        std::function<PlotArea *()> livePlotArea;
        std::function<PlotArea *()> replayPlotArea;
        std::function<PlotArea *()> currentPlotArea;
        std::function<ProtocolDockWidget *()> protocolDockWidget;
        std::function<ProtocolPanel *()> liveProtocolPanel;
        std::function<ProtocolPanel *()> replayProtocolPanel;
        std::function<ProtocolPanel *()> currentProtocolPanel;
    };

    explicit ProtocolDecodeController(QObject *parent = nullptr);
    ~ProtocolDecodeController() override;

    void setHost(const Host &host);

    const SerialDecoderConfig &config() const { return m_config; }
    void setConfig(const SerialDecoderConfig &cfg, bool syncPanels = true);

    ProtocolBusKind activeBus() const { return m_activeBus; }
    void setActiveBus(ProtocolBusKind bus, bool syncPanels = true);

    const SpiDecoderConfig &spiConfig() const { return m_spiConfig; }
    void setSpiConfig(const SpiDecoderConfig &cfg, bool syncPanels = true);

    const I2cDecoderConfig &i2cConfig() const { return m_i2cConfig; }
    void setI2cConfig(const I2cDecoderConfig &cfg, bool syncPanels = true);
    const CanDecoderConfig &canConfig() const { return m_canConfig; }
    void setCanConfig(const CanDecoderConfig &cfg, bool syncPanels = true);
    const Arinc429DecoderConfig &arinc429Config() const { return m_arinc429Config; }
    void setArinc429Config(const Arinc429DecoderConfig &cfg, bool syncPanels = true);
    const Mil1553DecoderConfig &mil1553Config() const { return m_mil1553Config; }
    void setMil1553Config(const Mil1553DecoderConfig &cfg, bool syncPanels = true);
    GenericBusFullConfig currentGenericBusFullConfig() const;

    bool isActiveBusEnabled() const;
    void setActiveBusEnabled(bool enabled, bool syncPanels = true);

    void scheduleDecode();
    void runWindowDecode();
    void handleAutoThreshold();
    void handleAutoBaud();
    void startFullRecordDecode(bool forceReparse = false);
    void cancelFullRecordDecode();
    void onReplayRecordChanged(const QString &directory, quint64 recordId, quint32 round);
    void applyCurrentOverlayToWidget(WaveformWidget *w, bool isLive) const;
    void invalidateCache();
    void shutdown();

    quint64 cacheHits() const { return m_cacheHits; }
    quint64 cacheMisses() const { return m_cacheMisses; }
    void resetCacheStats() { m_cacheHits = 0; m_cacheMisses = 0; }

signals:
    void statusMessage(const QString &message, int timeoutMs);
    void softTriggerHit(ProtocolBusKind bus, double startTimeMs, double endTimeMs, int frameIndex, const QString &summary);

private:
    struct DecodeParamKey {
        int protocol = 0;
        bool differential = false;
        int chA = 0;
        int chB = 1;
        bool enableRx = true;
        int rxChA = 2;
        int rxChB = 3;
        int baudRate = 115200;
        int dataBits = 8;
        int parity = 0;
        double stopBits = 1.0;
        int bitOrder = 0;
        double thresholdV = 1.65;
        double hysteresisV = 0.20;
        bool invertLogic = false;
        double packetGapChars = 3.5;
        bool decodeModbusRtu = false;

        bool operator==(const DecodeParamKey &o) const;
        static DecodeParamKey fromConfig(const SerialDecoderConfig &cfg);
    };

    struct DisplayOverlayKey {
        int protocol = 0;
        bool enabled = false;
        bool differential = false;
        int chA = 0;
        int chB = 1;
        bool enableRx = true;
        int rxChA = 2;
        int rxChB = 3;
        double thresholdV = 1.65;
        double hysteresisV = 0.20;
        int radix = 0;
        bool decodeModbusRtu = false;
        bool showBusOverlay = true;
        bool showDiffTrace = true;
        bool showThresholdLine = false;

        bool operator==(const DisplayOverlayKey &o) const;
        static DisplayOverlayKey fromConfig(const SerialDecoderConfig &cfg);
    };

    struct WindowCacheEntry {
        bool valid = false;
        const WaveformModel *modelPtr = nullptr;
        quint64 dataVersion = 0;
        bool fullStaticBuffer = false;
        bool isRecordReplay = false;
        const SmbReplayRecording *recPtr = nullptr;
        quint64 firstPoint = 0;
        quint64 endPoint = 0;
        double baseTimeMs = 0.0;
        double sampleRate = 0.0;
        DecodeParamKey paramKey;
        std::array<double, 4> chScaleFingerprints{};
        int acqProcessMode = 0;
        SerialDecodeResult result;
        quint64 generationId = 0;
    };

    struct PinnedRecordCache {
        bool valid = false;
        QString directory;
        quint64 recordId = 0;
        quint32 round = 0;
        quint64 totalPoints = 0;
        double triggerMs = 0.0;
        DecodeParamKey paramKey;
        std::array<double, 4> chScaleFingerprints{};
        SerialDecodeResult result;
        quint64 generationId = 0;
    };

    struct UiPushSignature {
        bool valid = false;
        quint64 resultGenId = 0;
        DisplayOverlayKey displayKey;
    };

    struct SpiDecodeParamKey {
        int sclkCh = 0;
        int mosiCh = 1;
        int misoCh = 2;
        int csCh = 3;
        int cpol = 0;
        int cpha = 0;
        int wordBits = 8;
        int bitOrder = 0;
        bool csActiveLow = true;
        double idleTimeoutUs = 10.0;
        double thresholdV = 1.65;
        double hysteresisV = 0.20;
        bool perChannelThreshold = false;
        double sclkThreshV = 1.65;
        double mosiThreshV = 1.65;
        double misoThreshV = 1.65;
        double csThreshV = 1.65;

        bool operator==(const SpiDecodeParamKey &o) const;
        static SpiDecodeParamKey fromConfig(const SpiDecoderConfig &cfg);
    };

    struct SpiDisplayOverlayKey {
        bool enabled = false;
        int sclkCh = 0;
        int mosiCh = 1;
        int misoCh = 2;
        int csCh = 3;
        bool csActiveLow = true;
        double thresholdV = 1.65;
        double hysteresisV = 0.20;
        bool perChannelThreshold = false;
        double sclkThreshV = 1.65;
        double mosiThreshV = 1.65;
        double misoThreshV = 1.65;
        double csThreshV = 1.65;
        int wordBits = 8;
        int radix = 0;
        bool showBusOverlay = true;
        bool showThresholdLine = false;

        bool operator==(const SpiDisplayOverlayKey &o) const;
        static SpiDisplayOverlayKey fromConfig(const SpiDecoderConfig &cfg);
    };

    struct SpiWindowCacheEntry {
        bool valid = false;
        const WaveformModel *modelPtr = nullptr;
        quint64 dataVersion = 0;
        bool fullStaticBuffer = false;
        bool isRecordReplay = false;
        const SmbReplayRecording *recPtr = nullptr;
        quint64 firstPoint = 0;
        quint64 endPoint = 0;
        double baseTimeMs = 0.0;
        double sampleRate = 0.0;
        SpiDecodeParamKey paramKey;
        std::array<double, 4> chScaleFingerprints{};
        int acqProcessMode = 0;
        SpiDecodeResult result;
        quint64 generationId = 0;
    };

    struct SpiPinnedRecordCache {
        bool valid = false;
        QString directory;
        quint64 recordId = 0;
        quint32 round = 0;
        quint64 totalPoints = 0;
        double triggerMs = 0.0;
        SpiDecodeParamKey paramKey;
        std::array<double, 4> chScaleFingerprints{};
        SpiDecodeResult result;
        quint64 generationId = 0;
    };

    struct BusPinnedRecordCache {
        bool valid = false;
        ProtocolBusKind bus = ProtocolBusKind::I2c;
        QString directory;
        quint64 recordId = 0;
        quint32 round = 0;
        quint64 totalPoints = 0;
        double triggerMs = 0.0;
        QString cacheKey;
        BusDecodeResult result;
        quint64 generationId = 0;
    };

    struct ActiveFullJob {
        bool running = false;
        ProtocolBusKind bus = ProtocolBusKind::Serial;
        quint64 jobId = 0;
        QString directory;
        quint64 recordId = 0;
        quint32 round = 0;
        quint64 totalPoints = 0;
        double triggerMs = 0.0;
        std::shared_ptr<const SmbReplayRecording> record;
        std::shared_ptr<std::atomic_bool> cancel;
        SerialDecoderConfig serCfg;
        SpiDecoderConfig spiCfg;
        GenericBusFullConfig busCfg;
        QString busCacheKey;
        DecodeParamKey serParamKey;
        SpiDecodeParamKey spiParamKey;
        std::array<double, 4> chScaleFingerprints{};
        quint64 streamingGenId = 0;
    };

    struct SpiUiPushSignature {
        bool valid = false;
        quint64 resultGenId = 0;
        SpiDisplayOverlayKey displayKey;
    };

    void runSerialWindowDecode();
    void runSpiWindowDecode();
    void runGenericBusWindowDecode();
    void pushResultToSide(int sideIdx, const SerialDecoderConfig &cfg,
                          const SerialDecodeResult &res, quint64 genId,
                          bool forcePush = false);
    void pushSpiResultToSide(int sideIdx, const SpiDecoderConfig &cfg,
                             const SpiDecodeResult &res, quint64 genId,
                             bool forcePush = false);
    void pushGenericBusResultToSide(int sideIdx, ProtocolBusKind bus, bool enabled,
                                    const BusDecodeResult &res);
    void checkSoftTriggerOnLiveSerial(const SerialDecoderConfig &cfg, const SerialDecodeResult &res);
    void checkSoftTriggerOnLiveSpi(const SpiDecoderConfig &cfg, const SpiDecodeResult &res);
    void checkSoftTriggerOnLiveBus(ProtocolBusKind bus, const BusDecodeResult &res);
    QList<int> requiredChannels(const SerialDecoderConfig &cfg) const;
    QList<int> requiredSpiChannels(const SpiDecoderConfig &cfg) const;

    Host m_host;
    ProtocolBusKind m_activeBus = ProtocolBusKind::Serial;
    SerialDecoderConfig m_config;
    SpiDecoderConfig m_spiConfig;
    I2cDecoderConfig m_i2cConfig;
    CanDecoderConfig m_canConfig;
    Arinc429DecoderConfig m_arinc429Config;
    Mil1553DecoderConfig m_mil1553Config;
    QTimer m_debounceTimer;
    QFutureWatcher<SerialDecodeResult> m_windowWatcher;
    QFutureWatcher<SpiDecodeResult> m_spiWindowWatcher;
    QFutureWatcher<BusDecodeResult> m_busWindowWatcher;
    ActiveFullJob m_activeFullJob;
    quint64 m_fullJobId = 0;
    quint64 m_windowRev = 0;
    bool m_windowInFlight = false;
    bool m_windowPending = false;
    bool m_spiWindowInFlight = false;
    bool m_spiWindowPending = false;
    bool m_busWindowInFlight = false;
    bool m_busWindowPending = false;
    quint64 m_nextResultGenId = 1;

    WindowCacheEntry m_windowCache[2]; // 0 = live, 1 = replay
    PinnedRecordCache m_pinnedRecord;
    UiPushSignature m_lastUiPush[2];
    std::array<double, 4> m_inFlightChFp{};
    int m_inFlightAcqMode = 0;

    SpiWindowCacheEntry m_spiWindowCache[2]; // 0 = live, 1 = replay
    SpiPinnedRecordCache m_spiPinnedRecord;
    BusPinnedRecordCache m_busPinnedRecord;
    SpiUiPushSignature m_spiLastUiPush[2];
    std::array<double, 4> m_spiInFlightChFp{};
    int m_spiInFlightAcqMode = 0;

    quint64 m_cacheHits = 0;
    quint64 m_cacheMisses = 0;
    QSet<QString> m_knownDiskCacheMissKeys;
};

#endif // PROTOCOL_DECODE_CONTROLLER_H
