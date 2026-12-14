#include "bus_protocol_decoders.h"
#include "protocol_dock_widget.h"
#include "protocol_panel.h"

#include <QApplication>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <cstdio>

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool cond, const char *expr, int line)
{
    if (cond) {
        ++g_pass;
    } else {
        ++g_fail;
        std::fprintf(stderr, "[FAIL] line %d: %s\n", line, expr);
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

void testI2cDecoder()
{
    std::printf("--- 1. I2C Decoder (7-bit, ReSTART, 10-bit, NACK) ---\n");
    using namespace BusProtocolDecoders;

    QVector<I2cSynthTx> txs;
    // Tx0: 7-bit Write to 0x50, data [0xA5, 0x3C], followed by ReSTART
    I2cSynthTx tx0;
    tx0.address = 0x50;
    tx0.isRead = false;
    tx0.data = {0xA5, 0x3C};
    tx0.repeatedStartAfter = true;
    txs.append(tx0);

    // Tx1: 7-bit Read from 0x50 after ReSTART, data [0x11, 0x22] (last byte master NACK is normal)
    I2cSynthTx tx1;
    tx1.address = 0x50;
    tx1.isRead = true;
    tx1.data = {0x11, 0x22};
    txs.append(tx1);

    // Tx2: 10-bit Write to 0x2A5, data [0x7E]
    I2cSynthTx tx2;
    tx2.address = 0x2A5;
    tx2.is10Bit = true;
    tx2.isRead = false;
    tx2.data = {0x7E};
    txs.append(tx2);

    // Tx3: 7-bit Write to 0x3A with address NACK
    I2cSynthTx tx3;
    tx3.address = 0x3A;
    tx3.isRead = false;
    tx3.nackAddress = true;
    txs.append(tx3);

    // Tx4: 7-bit Write to 0x42 with data byte 1 NACK
    I2cSynthTx tx4;
    tx4.address = 0x42;
    tx4.isRead = false;
    tx4.data = {0x99, 0x88};
    tx4.nackDataIndex = 1;
    txs.append(tx4);

    QVector<double> scl, sda;
    synthesizeI2cWaveform(txs, 100000.0, 4000000.0, scl, sda);
    I2cDecoderConfig cfg;
    cfg.enabled = true;
    const BusDecodeResult res = decodeI2c(cfg, 4000000.0, 0.0, scl, sda);
    CHECK(res.valid);
    CHECK(res.frames.size() == 5);
    if (res.frames.size() == 5) {
        CHECK(res.frames[0].primaryId == 0x50u && !res.frames[0].isReadOrRtr && !res.frames[0].hasError);
        CHECK(res.frames[0].payloadValues == QVector<quint32>({0xA5u, 0x3Cu}));
        CHECK(res.frames[0].spans.size() >= 6);

        CHECK(res.frames[1].primaryId == 0x50u && res.frames[1].isReadOrRtr && !res.frames[1].hasError);
        CHECK(res.frames[1].detailText.startsWith(QStringLiteral("ReSTART")));
        CHECK(res.frames[1].payloadValues == QVector<quint32>({0x11u, 0x22u}));

        CHECK(res.frames[2].isExtended && res.frames[2].primaryId == 0x2A5u && !res.frames[2].hasError);
        CHECK(res.frames[2].payloadValues == QVector<quint32>({0x7Eu}));

        CHECK(res.frames[3].primaryId == 0x3Au && res.frames[3].hasError);
        CHECK(res.frames[3].statusText.contains(QStringLiteral("NACK")));

        CHECK(res.frames[4].primaryId == 0x42u && res.frames[4].hasError);
        CHECK(res.frames[4].statusText.contains(QStringLiteral("D1 NACK")));
    }
    CHECK(res.totalErrorFrames() == 2);
}

void testCanDecoder()
{
    std::printf("--- 2. CAN 2.0A/2.0B Decoder (Std/Ext/RTR/Stuff/CRC15/Diff) ---\n");
    using namespace BusProtocolDecoders;

    QVector<CanSynthFrame> frames;
    // F0: Standard 11-bit with heavy bit-stuffing bytes (0x00, 0xFF, 0x00, 0xFF)
    CanSynthFrame f0;
    f0.id = 0x123;
    f0.extended = false;
    f0.data = {0x00, 0xFF, 0x00, 0xFF, 0xA5};
    frames.append(f0);

    // F1: Extended 29-bit frame
    CanSynthFrame f1;
    f1.id = 0x18DAF110;
    f1.extended = true;
    f1.data = {0x02, 0x10, 0x03};
    frames.append(f1);

    // F2: Standard Remote Frame (RTR)
    CanSynthFrame f2;
    f2.id = 0x2AA;
    f2.rtr = true;
    f2.dlc = 4;
    frames.append(f2);

    // F3: Corrupted CRC-15 frame
    CanSynthFrame f3;
    f3.id = 0x321;
    f3.data = {0xDE, 0xAD};
    f3.corruptCrc = true;
    frames.append(f3);

    // F4: Active error / bit-stuffing violation frame
    CanSynthFrame f4;
    f4.id = 0x100;
    f4.injectStuffError = true;
    frames.append(f4);

    // 2a. Single-ended CAN_RX
    QVector<double> chA, chB;
    synthesizeCanWaveform(frames, 500000, 10000000.0, false, chA, chB);
    CanDecoderConfig cfg;
    cfg.enabled = true;
    cfg.differential = false;
    cfg.bitrate = 500000;
    cfg.thresholdV = 1.65;
    cfg.invertLogic = false;

    const BusDecodeResult res = decodeCan(cfg, 10000000.0, 0.0, chA);
    CHECK(res.valid);
    CHECK(res.frames.size() == 5);
    if (res.frames.size() == 5) {
        CHECK(!res.frames[0].isExtended && res.frames[0].primaryId == 0x123u && !res.frames[0].hasError);
        CHECK(res.frames[0].payloadValues == QVector<quint32>({0x00u, 0xFFu, 0x00u, 0xFFu, 0xA5u}));

        CHECK(res.frames[1].isExtended && res.frames[1].primaryId == 0x18DAF110u && !res.frames[1].hasError);
        CHECK(res.frames[1].payloadValues == QVector<quint32>({0x02u, 0x10u, 0x03u}));

        CHECK(res.frames[2].isReadOrRtr && res.frames[2].primaryId == 0x2AAu && !res.frames[2].hasError);
        CHECK(res.frames[2].dataText == QStringLiteral("RTR(DLC=4)"));

        CHECK(res.frames[3].primaryId == 0x321u && res.frames[3].hasError);
        CHECK(res.frames[3].statusText.contains(QStringLiteral("CRC")));

        CHECK(res.frames[4].typeTag == QStringLiteral("CAN ERR") && res.frames[4].hasError);
    }

    // 2b. Differential CAN_H - CAN_L
    QVector<double> diffH, diffL;
    synthesizeCanWaveform({f0, f1}, 500000, 10000000.0, true, diffH, diffL);
    CanDecoderConfig diffCfg = cfg;
    diffCfg.differential = true;
    diffCfg.thresholdV = 0.9;
    diffCfg.invertLogic = true; // CAN_H - CAN_L: dominant = +2V (high), recessive = 0V (low)
    const BusDecodeResult diffRes = decodeCan(diffCfg, 10000000.0, 0.0, diffH, diffL);
    CHECK(diffRes.valid && diffRes.frames.size() == 2 && diffRes.totalErrorFrames() == 0);
    if (diffRes.frames.size() == 2) {
        CHECK(diffRes.frames[0].primaryId == 0x123u);
        CHECK(diffRes.frames[1].primaryId == 0x18DAF110u);
    }
}

void testArinc429Decoder()
{
    std::printf("--- 3. ARINC 429 Decoder (100k/12.5k RZ, Octal Label, SDI, Data, SSM, Parity) ---\n");
    using namespace BusProtocolDecoders;

    QVector<Arinc429WordSpec> words;
    words.append(Arinc429WordSpec{0203, 1, 0x12345u, 3, true, false});
    words.append(Arinc429WordSpec{0312, 2, 0x5A5A5u, 0, true, false});
    words.append(Arinc429WordSpec{0100, 3, 0x00FF0u, 2, true, true}); // corrupt odd parity

    QVector<double> a, b;
    synthesizeArinc429Waveform(words, 100000, 2000000.0, true, a, b);
    Arinc429DecoderConfig cfg;
    cfg.enabled = true;
    cfg.differential = true;
    cfg.bitrate = 100000;
    cfg.highThreshV = 3.0;
    cfg.lowThreshV = -3.0;
    cfg.oddParity = true;

    const BusDecodeResult res = decodeArinc429(cfg, 2000000.0, 0.0, a, b);
    CHECK(res.valid);
    CHECK(res.frames.size() == 3);
    if (res.frames.size() == 3) {
        CHECK(res.frames[0].primaryId == 0203u && !res.frames[0].hasError);
        CHECK(res.frames[0].idText.contains(QStringLiteral("L203")));
        CHECK(res.frames[0].payloadValues.size() == 4);
        CHECK(res.frames[0].payloadValues[0] == 1u);
        CHECK(res.frames[0].payloadValues[1] == 0x12345u);
        CHECK(res.frames[0].payloadValues[2] == 3u);

        CHECK(res.frames[1].primaryId == 0312u && !res.frames[1].hasError);
        CHECK(res.frames[1].payloadValues[1] == 0x5A5A5u);

        CHECK(res.frames[2].primaryId == 0100u && res.frames[2].hasError);
        CHECK(res.frames[2].statusText.contains(QStringLiteral("奇偶")));
    }

    // Low-speed 12.5 kbps single-ended Even parity
    QVector<Arinc429WordSpec> lowWords = {Arinc429WordSpec{0270, 0, 0x7ABCDu, 1, false, false}};
    QVector<double> lsA, lsB;
    synthesizeArinc429Waveform(lowWords, 12500, 250000.0, false, lsA, lsB);
    Arinc429DecoderConfig lsCfg = cfg;
    lsCfg.differential = false;
    lsCfg.bitrate = 12500;
    lsCfg.oddParity = false;
    const BusDecodeResult lsRes = decodeArinc429(lsCfg, 250000.0, 0.0, lsA);
    CHECK(lsRes.valid && lsRes.frames.size() == 1 && !lsRes.frames[0].hasError);
    if (lsRes.frames.size() == 1) {
        CHECK(lsRes.frames[0].primaryId == 0270u);
        CHECK(lsRes.frames[0].payloadValues[1] == 0x7ABCDu);
    }
}

void testMil1553Decoder()
{
    std::printf("--- 4. MIL-STD-1553B Decoder (Manchester II, 3us Sync, Cmd/Data/Sts, Errors) ---\n");
    using namespace BusProtocolDecoders;

    QVector<Mil1553WordSpec> words;
    // W0: Command RT=5, T/R=0(RX), SA=2, WC=2 (Note: bit15=0 -> merges with -1.5us sync tail into -2.0us!)
    Mil1553WordSpec w0;
    w0.kind = Mil1553WordKind::Command;
    w0.payload16 = packMil1553Command(5, false, 2, 2);
    w0.gapAfterUs = 0.0;
    words.append(w0);

    // W1: Data 0xBEEF (bit15=1 -> merges with +1.5us data sync tail into +2.0us!)
    Mil1553WordSpec w1;
    w1.kind = Mil1553WordKind::Data;
    w1.payload16 = 0xBEEFu;
    w1.gapAfterUs = 0.0;
    words.append(w1);

    // W2: Data 0x1234 followed by 6us response gap before RT Status word
    Mil1553WordSpec w2;
    w2.kind = Mil1553WordKind::Data;
    w2.payload16 = 0x1234u;
    w2.gapAfterUs = 6.0;
    words.append(w2);

    // W3: Status word from RT=5 (ME=0, BUSY=0) followed by 20us inter-message gap
    Mil1553WordSpec w3;
    w3.kind = Mil1553WordKind::Status;
    w3.payload16 = quint16(5u << 11);
    w3.gapAfterUs = 20.0;
    words.append(w3);

    // W4: Data word with corrupted parity
    Mil1553WordSpec w4;
    w4.kind = Mil1553WordKind::Data;
    w4.payload16 = 0x55AAu;
    w4.corruptParity = true;
    w4.gapAfterUs = 4.0;
    words.append(w4);

    // W5: Data word with Manchester encoding error
    Mil1553WordSpec w5;
    w5.kind = Mil1553WordKind::Data;
    w5.payload16 = 0xCAFEu;
    w5.injectManchesterError = true;
    words.append(w5);

    QVector<double> a, b;
    synthesizeMil1553Waveform(words, 1000000, 20000000.0, true, a, b);
    Mil1553DecoderConfig cfg;
    cfg.enabled = true;
    cfg.differential = true;
    cfg.bitrate = 1000000;
    cfg.highThreshV = 2.0;
    cfg.lowThreshV = -2.0;

    const BusDecodeResult res = decodeMil1553(cfg, 20000000.0, 0.0, a, b);
    CHECK(res.valid);
    CHECK(res.frames.size() == 6);
    if (res.frames.size() == 6) {
        CHECK(res.frames[0].typeTag == QStringLiteral("1553 CMD") && res.frames[0].primaryId == 5u && !res.frames[0].hasError);
        CHECK(res.frames[0].payloadValues[0] == w0.payload16);

        CHECK(res.frames[1].typeTag == QStringLiteral("1553 DATA") && !res.frames[1].hasError);
        CHECK(res.frames[1].payloadValues[0] == 0xBEEFu);

        CHECK(res.frames[2].typeTag == QStringLiteral("1553 DATA") && !res.frames[2].hasError);
        CHECK(res.frames[2].payloadValues[0] == 0x1234u);

        CHECK(res.frames[3].typeTag == QStringLiteral("1553 STS") && res.frames[3].primaryId == 5u && !res.frames[3].hasError);

        CHECK(res.frames[4].hasError && res.frames[4].statusText.contains(QStringLiteral("奇偶")));
        CHECK(res.frames[5].hasError && res.frames[5].statusText.contains(QStringLiteral("曼彻斯特")));
    }
}

void testPanelFilteringExportAndDockPages()
{
    std::printf("--- 5. ProtocolPanel Filtering, CSV/TXT Export & ProtocolDockWidget 4 Bus Pages ---\n");
    using namespace BusProtocolDecoders;

    auto *livePanel = new ProtocolPanel;
    auto *replayPanel = new ProtocolPanel;
    ProtocolDockWidget dock(livePanel, replayPanel);

    // 验证 4 个总线全部有独立配置页且无占位页
    for (ProtocolBusKind kind : {ProtocolBusKind::I2c, ProtocolBusKind::Can, ProtocolBusKind::Arinc429, ProtocolBusKind::Mil1553}) {
        dock.setActiveBus(kind);
        CHECK(dock.activeBus() == kind);
    }

    // 灌入 CAN 混合正常+异常结果，验证筛选与导出
    QVector<CanSynthFrame> fs(2);
    fs[0].id = 0x111; fs[0].data = {0xAA, 0xBB};
    fs[1].id = 0x222; fs[1].data = {0xCC}; fs[1].corruptCrc = true;
    QVector<double> a, b;
    synthesizeCanWaveform(fs, 500000, 10000000.0, false, a, b);
    CanDecoderConfig cfg; cfg.enabled = true; cfg.differential = false;
    const BusDecodeResult res = decodeCan(cfg, 10000000.0, 0.0, a);

    livePanel->setBusDecodeResult(ProtocolBusKind::Can, true, res);
    CHECK(livePanel->rowCount() == 2);
    CHECK(livePanel->hasExportableData());

    livePanel->setErrorsOnly(true);
    CHECK(livePanel->rowCount() == 1);

    QTemporaryDir tmp;
    CHECK(tmp.isValid());
    const QString allCsv = QDir(tmp.path()).filePath(QStringLiteral("can_all.csv"));
    const QString filtCsv = QDir(tmp.path()).filePath(QStringLiteral("can_filt.csv"));
    const QString errCsv = QDir(tmp.path()).filePath(QStringLiteral("can_err.csv"));
    const QString rptTxt = QDir(tmp.path()).filePath(QStringLiteral("can_rpt.txt"));
    QString err;
    CHECK(livePanel->exportCsvToFile(allCsv, &err));
    CHECK(livePanel->exportFilteredCsvToFile(filtCsv, &err));
    CHECK(livePanel->exportErrorsCsvToFile(errCsv, &err));
    CHECK(livePanel->exportReportToFile(rptTxt, &err));

    auto readAll = [](const QString &p) -> QString {
        QFile f(p);
        if (!f.open(QIODevice::ReadOnly)) return {};
        return QString::fromUtf8(f.readAll());
    };
    const QString allStr = readAll(allCsv);
    const QString errStr = readAll(errCsv);
    const QString rptStr = readAll(rptTxt);
    CHECK(allStr.contains(QStringLiteral("0x111")) && allStr.contains(QStringLiteral("0x222")));
    CHECK(!errStr.contains(QStringLiteral("0x111")) && errStr.contains(QStringLiteral("0x222")));
    CHECK(rptStr.contains(QStringLiteral("CAN")) && rptStr.contains(QStringLiteral("异常帧数：1")));
}

} // namespace

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    QApplication app(argc, argv);

    testI2cDecoder();
    testCanDecoder();
    testArinc429Decoder();
    testMil1553Decoder();
    testPanelFilteringExportAndDockPages();

    std::printf("\n========================================\n");
    std::printf("Bus Decoders Tests: %d PASSED, %d FAILED\n", g_pass, g_fail);
    std::printf("========================================\n");
    return g_fail == 0 ? 0 : 1;
}
