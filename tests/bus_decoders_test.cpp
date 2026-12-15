#include "MainWindow.h"
#include "bus_protocol_decoders.h"
#include "channel_quick_popup.h"
#include "local_pcie_backend.h"
#include "local_v2_recorder.h"
#include "measure_panel.h"
#include "protocol_decode_controller.h"
#include "protocol_decode_store.h"
#include "protocol_dock_widget.h"
#include "protocol_error_monitor.h"
#include "protocol_panel.h"
#include "scope_quick_bar.h"
#include "scope_theme.h"
#include "serial_decoder.h"
#include "si_unit_input.h"
#include "smb_protocol_engine.h"
#include "smb_record_reader.h"
#include "tdms_reader.h"
#include "test_report_exporter.h"
#include "toast_notification.h"
#include "voltageconverter.h"
#include "waveformmodel.h"
#include "waveformwidget.h"

#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTableView>
#include <QTemporaryDir>
#include <QThread>
#include <array>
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

void testHighLevelSemanticsHla()
{
    std::printf("--- 6. High-Level Semantics (Modbus RTU, CAN DBC, A429 BNR, 1553B Tx Audit) ---\n");
    using namespace BusProtocolDecoders;

    // 6.1 Modbus RTU over RS-485 (FC03 Request, FC03 Response, FC83 Exception, Bad CRC)
    auto appendModbusCrc = [](QByteArray pkt) -> QByteArray {
        const quint16 crc = SerialDecoder::computeModbusCrc16(
            reinterpret_cast<const quint8 *>(pkt.constData()), pkt.size());
        pkt.append(char(crc & 0xFFu));
        pkt.append(char((crc >> 8) & 0xFFu));
        return pkt;
    };

    const QByteArray req03 = appendModbusCrc(QByteArray::fromHex("010300100002"));
    const QByteArray rsp03 = appendModbusCrc(QByteArray::fromHex("01030400FA012C"));
    const QByteArray exc83 = appendModbusCrc(QByteArray::fromHex("018302"));
    QByteArray badCrc = appendModbusCrc(QByteArray::fromHex("010600201234"));
    badCrc[badCrc.size() - 1] = char(quint8(badCrc.at(badCrc.size() - 1)) ^ 0xFFu);

    auto decodeSingleModbus = [](const QByteArray &raw) -> SerialDecodeResult {
        QVector<double> a, b, rxA, rxB;
        SerialDecoder::synthesizeTestWaveform(
            SerialProtocol::Rs485, raw, QByteArray(), 115200, 2000000.0,
            SerialParity::None, 1.0, a, b, rxA, rxB);
        SerialDecoderConfig sc;
        sc.applyProtocolPreset(SerialProtocol::Rs485);
        sc.enabled = true;
        sc.differential = true;
        sc.baudRate = 115200;
        sc.decodeModbusRtu = true;
        return SerialDecoder::decodeBuffer(sc, 2000000.0, 0.0, a, b);
    };

    const SerialDecodeResult mbReqRes = decodeSingleModbus(req03);
    CHECK(mbReqRes.valid && mbReqRes.packetCount() == 1ULL);
    bool crcErr = true;
    const QString mbReqTxt = mbReqRes.formatPacketModbus(0, &crcErr);
    CHECK(!crcErr);
    CHECK(mbReqTxt.contains(QStringLiteral("从站#1")) && mbReqTxt.contains(QStringLiteral("0x0010")) &&
          mbReqTxt.contains(QStringLiteral("CRC=OK")));

    const SerialDecodeResult mbRspRes = decodeSingleModbus(rsp03);
    CHECK(mbRspRes.valid && mbRspRes.packetCount() == 1ULL);
    const QString mbRspTxt = mbRspRes.formatPacketModbus(0, &crcErr);
    CHECK(!crcErr && mbRspTxt.contains(QStringLiteral("0x00FA(250)")) && mbRspTxt.contains(QStringLiteral("0x012C(300)")));

    const SerialDecodeResult mbExcRes = decodeSingleModbus(exc83);
    CHECK(mbExcRes.valid && mbExcRes.packetCount() == 1ULL);
    const QString mbExcTxt = mbExcRes.formatPacketModbus(0, &crcErr);
    CHECK(!crcErr && mbExcTxt.contains(QStringLiteral("异常")) && mbExcTxt.contains(QStringLiteral("非法数据地址")));

    const SerialDecodeResult mbBadRes = decodeSingleModbus(badCrc);
    CHECK(mbBadRes.valid && mbBadRes.packetCount() == 1ULL);
    const QString mbBadTxt = mbBadRes.formatPacketModbus(0, &crcErr);
    CHECK(crcErr && mbBadTxt.contains(QStringLiteral("CRC错")));
    CHECK(mbBadRes.packetHeaderAt(0).errorCount > 0);

    // Verify ProtocolPanel Modbus column header & CSV export
    {
        ProtocolPanel panel;
        SerialDecoderConfig sc;
        sc.applyProtocolPreset(SerialProtocol::Rs485);
        sc.enabled = true;
        sc.decodeModbusRtu = true;
        panel.setPacketView(true);
        panel.setDecodeResult(sc, mbReqRes);
        CHECK(panel.tableView()->model()->headerData(5, Qt::Horizontal).toString().contains(QStringLiteral("Modbus")));
    }

    // 6.2 CAN Vector .dbc physical signal unpacking (Intel LE @1+ & Motorola BE @0-)
    QTemporaryDir tmpDbcDir;
    CHECK(tmpDbcDir.isValid());
    const QString dbcPath = QDir(tmpDbcDir.path()).filePath(QStringLiteral("powertrain.dbc"));
    {
        QFile df(dbcPath);
        CHECK(df.open(QIODevice::WriteOnly));
        const QByteArray dbcText =
            "VERSION \"\"\n\n"
            "BO_ 291 EngineStatus: 8 ECU\n"
            " SG_ EngineRPM : 0|16@1+ (0.25,0) [0|16383.75] \"rpm\" Vector__XXX\n"
            " SG_ CoolantTemp : 23|16@0- (0.1,-40) [-40|215] \"degC\" Vector__XXX\n";
        df.write(dbcText);
        df.close();
    }
    // ID 291 = 0x123. EngineRPM raw = 8000 (0x1F40 -> LE bytes [0x40, 0x1F]) => 2000 rpm.
    // CoolantTemp Motorola @0- startBit=23 (MSB of byte 2), 16-bit -> bytes [2,3] big-endian:
    // raw = 1250 (0x04E2 -> bytes [0x04, 0xE2]) => 1250*0.1 - 40 = 85 degC!
    CanSynthFrame dbcFrame;
    dbcFrame.id = 0x123;
    dbcFrame.data = {0x40, 0x1F, 0x04, 0xE2, 0x00, 0x00, 0x00, 0x00};
    QVector<double> canA, canB;
    synthesizeCanWaveform({dbcFrame}, 500000, 10000000.0, false, canA, canB);
    CanDecoderConfig canCfg;
    canCfg.enabled = true;
    canCfg.bitrate = 500000;
    canCfg.enableDbc = true;
    canCfg.dbcFilePath = dbcPath;
    const BusDecodeResult canRes = decodeCan(canCfg, 10000000.0, 0.0, canA);
    CHECK(canRes.valid && canRes.frames.size() == 1);
    if (canRes.frames.size() == 1) {
        CHECK(canRes.frames[0].detailText.contains(QStringLiteral("EngineStatus")));
        CHECK(canRes.frames[0].detailText.contains(QStringLiteral("EngineRPM=2000 rpm")));
        CHECK(canRes.frames[0].detailText.contains(QStringLiteral("CoolantTemp=85 degC")));
        // Also verify CompactBusFrame round-trip preserves DBC unpacking!
        const CompactBusFrame cf = packBusFrameToCompact(ProtocolBusKind::Can, canRes.frames[0]);
        const BusDecodedFrame unpacked = unpackCompactBusFrame(
            cf, 0, 10000000.0, 0.0, SerialDisplayRadix::Hex, 1u, dbcPath);
        CHECK(unpacked.detailText.contains(QStringLiteral("EngineRPM=2000 rpm")));
        CHECK(unpacked.detailText.contains(QStringLiteral("CoolantTemp=85 degC")));
    }

    // 6.3 ARINC 429 Avionics BNR Engineering Units
    // Label 203 (Altitude, 17 sig bits, scale 131072 ft):
    // bit18 = sign(0), bits 17..1 = +20000 -> data19 = (20000 << 1) = 40000
    QVector<Arinc429WordSpec> a429Words;
    a429Words.append(Arinc429WordSpec{0203, 0, 40000u, 3, true, false});
    QVector<double> a429A, a429B;
    synthesizeArinc429Waveform(a429Words, 100000, 2000000.0, true, a429A, a429B);
    Arinc429DecoderConfig a429Cfg;
    a429Cfg.enabled = true;
    a429Cfg.decodeEngineeringUnits = true;
    const BusDecodeResult a429Res = decodeArinc429(a429Cfg, 2000000.0, 0.0, a429A, a429B);
    CHECK(a429Res.valid && a429Res.frames.size() == 1);
    if (a429Res.frames.size() == 1) {
        CHECK(a429Res.frames[0].detailText.contains(QStringLiteral("气压高度=20000")));
        CHECK(a429Res.frames[0].detailText.contains(QStringLiteral("NO(正常)")));
    }

    // 6.4 MIL-STD-1553B Transaction Audit (RT Turnaround > 12us & Word Count Mismatch)
    QVector<Mil1553WordSpec> mWords;
    // Msg1: RT=4 T=1(TX) SA=1 WC=2, RT responds after 16.0 us (>12us violation!) with only 1 Data word (<2 violation!)
    Mil1553WordSpec mCmd1;
    mCmd1.kind = Mil1553WordKind::Command;
    mCmd1.payload16 = packMil1553Command(4, true, 1, 2);
    mCmd1.gapAfterUs = 16.0;
    mWords.append(mCmd1);

    Mil1553WordSpec mSts1;
    mSts1.kind = Mil1553WordKind::Status;
    mSts1.payload16 = quint16(4u << 11);
    mSts1.gapAfterUs = 0.0;
    mWords.append(mSts1);

    Mil1553WordSpec mDat1;
    mDat1.kind = Mil1553WordKind::Data;
    mDat1.payload16 = 0x1111u;
    mDat1.gapAfterUs = 25.0; // ends transaction early with 1 word instead of 2!
    mWords.append(mDat1);

    // Msg2: Next command starts -> triggers WC audit on Msg1!
    Mil1553WordSpec mCmd2;
    mCmd2.kind = Mil1553WordKind::Command;
    mCmd2.payload16 = packMil1553Command(2, true, 1, 1);
    mCmd2.gapAfterUs = 6.0;
    mWords.append(mCmd2);

    Mil1553WordSpec mSts2;
    mSts2.kind = Mil1553WordKind::Status;
    mSts2.payload16 = quint16(2u << 11);
    mWords.append(mSts2);

    Mil1553WordSpec mDat2;
    mDat2.kind = Mil1553WordKind::Data;
    mDat2.payload16 = 0x2222u;
    mDat2.gapAfterUs = 25.0;
    mWords.append(mDat2);

    // Msg3: Unanswered Command at EOF -> must flag RT无状态响应!
    Mil1553WordSpec mCmd3;
    mCmd3.kind = Mil1553WordKind::Command;
    mCmd3.payload16 = packMil1553Command(7, true, 3, 1);
    mWords.append(mCmd3);

    QVector<double> m1553A, m1553B;
    synthesizeMil1553Waveform(mWords, 1000000, 20000000.0, true, m1553A, m1553B);
    Mil1553DecoderConfig mCfg;
    mCfg.enabled = true;
    mCfg.checkTransactionRules = true;
    const BusDecodeResult mRes = decodeMil1553(mCfg, 20000000.0, 0.0, m1553A, m1553B);
    CHECK(mRes.valid && mRes.frames.size() == 7);
    if (mRes.frames.size() == 7) {
        // Msg1 STS has both RT response timeout (>12us) and word-count mismatch (1/2); Msg2 is clean; Msg3 CMD has no-response error!
        CHECK(!mRes.frames[0].hasError);
        CHECK(mRes.frames[1].hasError &&
              mRes.frames[1].statusText.contains(QStringLiteral("RT响应超时")) &&
              mRes.frames[1].statusText.contains(QStringLiteral("字数不符")));
        CHECK(!mRes.frames[3].hasError && !mRes.frames[4].hasError && !mRes.frames[5].hasError);
        CHECK(mRes.frames[6].hasError && mRes.frames[6].statusText.contains(QStringLiteral("无状态响应")));
    }
}

void testOutOfCoreWddecMonitorSoftTriggerAndNyquist()
{
    std::printf("--- 7. Nyquist Guardrails, 6-Bus ErrorMonitor, Soft-Trigger & .wddec Out-of-Core Engine ---\n");
    using namespace BusProtocolDecoders;

    // 7.1 Nyquist Guardrail UI verification (WD6522 1 MSa/s vs WD7104 10 MSa/s)
    {
        auto *lp = new ProtocolPanel;
        auto *rp = new ProtocolPanel;
        ProtocolDockWidget dock(lp, rp);

        // Replay & Live Monitor boxes must now be visible for all 6 buses!
        dock.setActiveBus(ProtocolBusKind::Mil1553);
        dock.setLiveMode(true);
        dock.setRecordReplayMode(false);
        CHECK(!dock.liveMonitorBox()->isHidden());
        dock.setLiveMode(false);
        dock.setRecordReplayMode(true);
        CHECK(!dock.replayBox()->isHidden());

        // 1 MSa/s on 1 Mbps 1553B -> 1.0x/bit -> Red Nyquist warning (#F05454)
        dock.setBusOversampleInfo(ProtocolBusKind::Mil1553, 1000000.0);
        QLabel *lbl1553 = dock.oversampleLabelForBus(ProtocolBusKind::Mil1553);
        CHECK(lbl1553 != nullptr);
        if (lbl1553) {
            CHECK(lbl1553->text().contains(QStringLiteral("欠采样")));
            CHECK(lbl1553->styleSheet().contains(QStringLiteral("#F05454")));
        }

        // 10 MSa/s on 1 Mbps 1553B -> 10.0x/bit -> Cyan healthy (#7FE0FF)
        dock.setBusOversampleInfo(ProtocolBusKind::Mil1553, 10000000.0);
        if (lbl1553) {
            CHECK(lbl1553->text().contains(QStringLiteral("充足")));
            CHECK(lbl1553->styleSheet().contains(QStringLiteral("#7FE0FF")));
        }

        // 1 MSa/s on 500 kbps CAN -> 2.0x/bit -> Red Nyquist warning (#F05454)
        dock.setActiveBus(ProtocolBusKind::Can);
        dock.setBusOversampleInfo(ProtocolBusKind::Can, 1000000.0);
        QLabel *lblCan = dock.oversampleLabelForBus(ProtocolBusKind::Can);
        CHECK(lblCan && lblCan->styleSheet().contains(QStringLiteral("#F05454")));
    }

    // 7.2 End-to-End 7x24h ProtocolErrorMonitor + Soft-Trigger + .wddec Out-of-Core Replay across all 4 buses
    QTemporaryDir tmpRoot;
    CHECK(tmpRoot.isValid());
    const QString cacheDir = QDir(tmpRoot.path()).filePath(QStringLiteral("wddec_cache"));
    ProtocolDecodeCache::setCacheDirectoryOverride(cacheDir);

    const ProtocolBusKind testBuses[4] = {
        ProtocolBusKind::I2c,
        ProtocolBusKind::Can,
        ProtocolBusKind::Arinc429,
        ProtocolBusKind::Mil1553
    };

    for (int bi = 0; bi < 4; ++bi) {
        const ProtocolBusKind bus = testBuses[bi];
        WaveformModel model(nullptr, 4, true);
        GenericBusFullConfig busCfg;
        busCfg.bus = bus;
        busCfg.i2c.enabled = (bus == ProtocolBusKind::I2c);
        busCfg.can.enabled = (bus == ProtocolBusKind::Can);
        busCfg.a429.enabled = (bus == ProtocolBusKind::Arinc429);
        busCfg.m1553.enabled = (bus == ProtocolBusKind::Mil1553);

        ProtocolErrorMonitorConfig monCfg;
        monCfg.saveRootDir = QDir(tmpRoot.path()).filePath(QStringLiteral("mon_%1").arg(int(bus)));
        monCfg.preTriggerMs = 3.0;
        monCfg.postTriggerMs = 5.0;
        monCfg.cooldownMs = 100.0;
        monCfg.catchGenericBusErr = true;
        monCfg.stopAcquisitionOnHit = true;

        ProtocolErrorMonitor monitor;
        int softStopHits = 0;
        QObject::connect(&monitor, &ProtocolErrorMonitor::softTriggerStopRequested,
                         [&softStopHits](ProtocolBusKind, const QString &, const QString &) {
            ++softStopHits;
        });

        QString err;
        CHECK(monitor.start(&model, bus, SerialDecoderConfig{}, SpiDecoderConfig{}, monCfg, &err, busCfg));
        CHECK(monitor.injectSimulatedError(&model, &err));
        CHECK(monitor.waitForPendingSaves(5000));
        CHECK(softStopHits == 1);
        CHECK(monitor.events().size() == 1);
        if (monitor.events().isEmpty()) {
            monitor.stop();
            continue;
        }

        const ProtocolErrorEvent ev = monitor.events().first();
        CHECK(ev.busKind == bus);
        const QString tdmsPath = QDir(ev.recordDir).filePath(QStringLiteral("capture.tdms"));
        CHECK(QFileInfo::exists(tdmsPath));
        CHECK(QFileInfo::exists(QDir(ev.recordDir).filePath(QStringLiteral("decoded_snippet.csv"))));
        CHECK(!QFileInfo::exists(QDir(ev.recordDir).filePath(QStringLiteral("error_event.json"))));
        CHECK(!QFileInfo::exists(QDir(ev.recordDir).filePath(QStringLiteral("seg-00000000.bin"))));

        // Verify pure TDMS round-trip via TdmsReader
        const TdmsReadResult tdms = TdmsReader::readFile(tdmsPath);
        CHECK(tdms.valid);
        CHECK(tdms.hasTrigger && tdms.triggerPoint == qint64(ev.errorOffsetSample));
        CHECK(!tdms.channels.isEmpty());

        // Write the captured TDMS channels into a real SMB v2 recording fixture to verify
        // Out-of-Core SmbProtocolEngine::decodeGenericBusRecording + .wddec cache + paged UI!
        const QString smbRoot = QDir(tmpRoot.path()).filePath(QStringLiteral("smb_%1").arg(int(bus)));
        QDir().mkpath(smbRoot);
        LocalRecordOpenConfig recCfg;
        recCfg.rootDir = smbRoot;
        recCfg.acqMode = 0;
        recCfg.sampleRateHz = quint32(qMax(1.0, tdms.channels.first().sampleRateHz));
        recCfg.cardRange = tdms.channels.first().cardRange;
        recCfg.configuredPointsPerCh = tdms.totalPointsAvailable;
        recCfg.hasTrigger = true;
        recCfg.triggerPoint = quint64(ev.errorOffsetSample);
        std::vector<int16_t> planar;
        const quint32 nPts = quint32(tdms.channels.first().rawInt16.size());
        planar.reserve(size_t(tdms.channels.size()) * size_t(nPts));
        for (const auto &ch : tdms.channels) {
            const int chIdx = ch.channelIndex >= 0 ? ch.channelIndex : 0;
            recCfg.channelMask |= (1u << chIdx);
            LocalRecordChannelMeta cm;
            cm.ch = uint8_t(chIdx);
            cm.name = ch.name;
            cm.rangeCode = 5;
            cm.rangeV = 5.0;
            cm.scaleVPerLsb = ch.scaleVPerLsb;
            cm.offsetV = ch.offsetV;
            recCfg.channels.push_back(cm);
            planar.insert(planar.end(), ch.rawInt16.cbegin(), ch.rawInt16.cend());
        }
        LocalV2Recorder recorder;
        CHECK(recorder.open(recCfg, &err));
        CHECK(recorder.pushBlock(std::move(planar), nPts, 1796050800000000000LL, 1000000LL));
        CHECK(recorder.finish(0, 1));

        const auto recs = listSmbRecords(smbRoot);
        CHECK(recs.size() == 1);
        if (!recs.isEmpty()) {
            const SmbReplayRecording rep = openSmbReplay(recs.first(), 0);
            CHECK(rep.error.isEmpty());
            std::array<SerialDecoder::ChannelScaling, 32> scaling{};
            for (int c = 0; c < 32; ++c) {
                scaling[size_t(c)].scale = rep.info.channelScaleVPerLsb(c);
                scaling[size_t(c)].offset = rep.info.channelOffsetV(c);
            }

            const BusDecodeResult fullRes = SmbProtocolEngine::decodeGenericBusRecording(
                rep, busCfg, scaling, 0.0, nullptr, nullptr, nullptr, true, true);
            CHECK(fullRes.valid);
            CHECK(fullRes.isPaged());
            CHECK(fullRes.frameCount() >= 2ULL);
            CHECK(fullRes.totalErrorFrameCount() >= 1ULL);

            // Verify 0 ms .wddec persistent cache hit!
            BusDecodeResult cachedRes;
            CHECK(SmbProtocolEngine::tryOpenCachedGenericBus(rep, busCfg, scaling, 0.0, cachedRes));
            CHECK(cachedRes.valid && cachedRes.fromDiskCache && cachedRes.isPaged());
            CHECK(cachedRes.frameCount() == fullRes.frameCount());
            CHECK(cachedRes.totalErrorFrameCount() == fullRes.totalErrorFrameCount());

            // Verify virtualized paged ProtocolPanel & WaveformWidget overlay rendering (with empty legacy frames vector!)
            BusDecodeResult purePaged = cachedRes;
            purePaged.frames.clear();
            CHECK(purePaged.isPaged() && purePaged.frames.isEmpty() && purePaged.frameCount() >= 2ULL);

            ProtocolPanel panel;
            panel.setBusDecodeResult(bus, true, purePaged);
            CHECK(panel.rowCount() == int(purePaged.frameCount()));
            panel.setErrorsOnly(true);
            CHECK(panel.rowCount() == int(purePaged.totalErrorFrameCount()));

            const QString pagedCsv = QDir(tmpRoot.path()).filePath(QStringLiteral("paged_%1.csv").arg(int(bus)));
            CHECK(panel.exportCsvToFile(pagedCsv, &err));
            CHECK(QFileInfo(pagedCsv).size() > 64);

            WaveformWidget plot(&model);
            plot.resize(800, 320);
            plot.setBusDecodeOverlay(bus, true, true, false,
                                     busCfg.primaryChannel(), busCfg.secondaryChannel(),
                                     1.65, -1.65, purePaged);
            const QPixmap snap = plot.grab();
            CHECK(!snap.isNull());
        }
        monitor.stop();
    }

    ProtocolDecodeCache::setCacheDirectoryOverride(QString());
}

// ============================================================================
// 8. MainWindow TDMS Export/Replay & JSON Preset Round-Trip
// ============================================================================
void testMainWindowTdmsAndJsonPresetRoundTrip()
{
    std::printf("--- 8. MainWindow Universal TDMS Replay & JSON Preset Round-Trip ---\n");
    QTemporaryDir tmp;
    CHECK(tmp.isValid());

    auto *backend = new LocalPcieBackend(nullptr);
    backend->setLocalStorageRoot(tmp.path());
    backend->setCustomBoardProbe([]() {
        LocalBoardProbeResult r;
        r.diagnostics << QStringLiteral("模拟无卡离线环境");
        return r;
    });
    MainWindow win(nullptr, MainWindow::Edition::LocalPcie, backend);
    auto *liveModel = win.model();
    CHECK(liveModel != nullptr);
    if (!liveModel) return;

    auto &c0 = liveModel->channelWritable(0);
    c0.enabled = c0.visible = true;
    c0.sampleRate = 2000000.0;
    c0.rangeVpp = 5.0;
    c0.probe = 1.0;
    c0.cardRange = 0;
    c0.alias = QStringLiteral("TX_MAIN");
    c0.samples.resize(512);
    for (int i = 0; i < 512; ++i)
        c0.samples[i] = qint16((i * 19) % 10000 - 5000);
    c0.offlineData = true;

    const QString tdmsPath = QDir(tmp.path()).filePath(QStringLiteral("roundtrip.tdms"));
    QString err;
    CHECK(win.exportTdmsToFile(tdmsPath, &err));
    CHECK(QFileInfo(tdmsPath).size() > 1024);

    CHECK(win.openReplayFile(tdmsPath, &err));
    const auto *repModel = win.replayModel();
    CHECK(repModel != nullptr);
    if (repModel) {
        const auto &rc0 = repModel->channel(0);
        CHECK(rc0.enabled);
        CHECK(rc0.samples.size() == 512);
        CHECK(rc0.samples.at(0) == c0.samples.at(0));
        CHECK(rc0.samples.at(511) == c0.samples.at(511));
        CHECK(rc0.alias == QStringLiteral("TX_MAIN"));
        CHECK(std::fabs(rc0.sampleRate - 2000000.0) < 1.0);
        CHECK(std::fabs(VoltageConverter::makeK(rc0.rangeVpp, rc0.probe, rc0.cardRange) -
                        VoltageConverter::makeK(5.0, 1.0, 0)) < 1e-12);
    }

    const QString presetPath = QDir(tmp.path()).filePath(QStringLiteral("scope_preset.json"));
    CHECK(win.savePresetToFile(presetPath, &err));
    CHECK(QFileInfo(presetPath).size() > 64);
    CHECK(win.loadPresetFromFile(presetPath, &err));
}

// ============================================================================
// 9. Flagship Instrument Upgrades: SI Input, Mask Limit Pass/Fail,
//    On-Trace Measurement Callouts, HUD Popovers, Toast & HTML5 Test Report
// ============================================================================
void testFlagshipUiMaskSiCalloutAndReport()
{
    std::printf("--- 9. Flagship UI: SI SpinBox, Mask Limit Pass/Fail, Callouts, Popovers & HTML5 Report ---\n");

    // 9.1 SI Physical Quantity Parser & Auto-Ranging SpinBox
    {
        double v = 0.0;
        CHECK(SiUnitParser::parseSiText(QStringLiteral("500n"), 1e-3, QStringLiteral("s"), &v));
        CHECK(std::fabs(v - 0.0005) < 1e-9);
        CHECK(SiUnitParser::formatSiAuto(0.0005, 1e-3, QStringLiteral("s"), QStringLiteral("/div"))
              == QStringLiteral("500 ns/div"));

        CHECK(SiUnitParser::parseSiText(QStringLiteral("25u"), 1e-3, QStringLiteral("s"), &v));
        CHECK(std::fabs(v - 0.025) < 1e-9);
        CHECK(SiUnitParser::formatSiAuto(0.025, 1e-3, QStringLiteral("s"), QStringLiteral("/div"))
              == QStringLiteral("25 µs/div"));

        CHECK(SiUnitParser::parseSiText(QStringLiteral("10ms"), 1e-3, QStringLiteral("s"), &v));
        CHECK(std::fabs(v - 10.0) < 1e-9);

        CHECK(SiUnitParser::parseSiText(QStringLiteral("20mV"), 1.0, QStringLiteral("V"), &v));
        CHECK(std::fabs(v - 0.02) < 1e-9);
        CHECK(SiUnitParser::formatSiAuto(0.02, 1.0, QStringLiteral("V"), QStringLiteral("/div"))
              == QStringLiteral("20 mV/div"));

        CHECK(SiUnitParser::parseSiText(QStringLiteral("-1.65V"), 1.0, QStringLiteral("V"), &v));
        CHECK(std::fabs(v - (-1.65)) < 1e-9);

        CHECK(SiUnitParser::parseSiText(QStringLiteral("115.2kHz"), 1.0, QStringLiteral("Hz"), &v));
        CHECK(std::fabs(v - 115200.0) < 1e-3);

        SiDoubleSpinBox spin(1.0, QStringLiteral("V"), QStringLiteral("/div"), true);
        spin.setRange(0.001, 1000.0);
        spin.setValue(0.02);
        CHECK(spin.textFromValue(spin.value()) == QStringLiteral("20 mV/div"));
        spin.stepBy(1);
        CHECK(std::fabs(spin.value() - 0.05) < 1e-9);
        spin.stepBy(1);
        CHECK(std::fabs(spin.value() - 0.1) < 1e-9);
        CHECK(std::fabs(spin.valueFromText(QStringLiteral("2.5V")) - 2.5) < 1e-9);
    }

    QTemporaryDir tmp;
    CHECK(tmp.isValid());

    auto *backend = new LocalPcieBackend(nullptr);
    backend->setLocalStorageRoot(tmp.path());
    backend->setCustomBoardProbe([]() {
        LocalBoardProbeResult r;
        r.diagnostics << QStringLiteral("模拟无卡离线环境");
        return r;
    });

    MainWindow win(nullptr, MainWindow::Edition::LocalPcie, backend);
    win.resize(1480, 880);

    // Regression guard: ensure static-library CMake build never dead-strips ui_assets.qrc
    CHECK(!QPixmap(QStringLiteral(":/ui/yunsuo_wings.png")).isNull());
    CHECK(!QPixmap(QStringLiteral(":/ui/yunsuo_logo_dark.png")).isNull());
    CHECK(!QPixmap(QStringLiteral(":/ui/arrow_down.png")).isNull());
    if (auto *brandIcon = win.findChild<QLabel *>(QStringLiteral("brandWingsIcon"))) {
        CHECK(brandIcon->pixmap() != nullptr && !brandIcon->pixmap()->isNull());
    } else {
        CHECK(false);
    }
    if (!qEnvironmentVariableIsEmpty("QA_SCREENSHOT_DIR")) {
        QDir().mkpath(qEnvironmentVariable("QA_SCREENSHOT_DIR"));
        win.show();
        QApplication::processEvents();
        win.grab().save(QDir(qEnvironmentVariable("QA_SCREENSHOT_DIR"))
                            .filePath(QStringLiteral("logo_restored_verify.png")), "PNG");
    }

    // Verify ScopeQuickBar SI timebase formatting fixes sub-microsecond display
    CHECK(win.quickBar() != nullptr);
    if (win.quickBar() && win.quickBar()->timeBaseSpin()) {
        win.quickBar()->syncHorizontal(0.0005, 0.0, false, 1.0);
        CHECK(win.quickBar()->timeBaseSpin()->text() == QStringLiteral("500 ns/div"));
        win.quickBar()->syncHorizontal(0.05, 0.0, false, 1.0);
        CHECK(win.quickBar()->timeBaseSpin()->text() == QStringLiteral("50 µs/div"));
    }

    auto *model = win.model();
    auto *plot = win.livePlotArea() ? win.livePlotArea()->activeWidget() : nullptr;
    CHECK(model != nullptr && plot != nullptr);
    if (!model || !plot) return;

    // Cold-boot persistence must always default to 0 ms (Off) with no leftover afterglow
    CHECK(plot->persistenceMs() == 0);
    {
        // Legacy preset JSON with non-standard persistenceMs (e.g. 1200) must normalize cleanly to a valid UI preset
        const QString legacyPresetPath = QDir(tmp.path()).filePath(QStringLiteral("legacy_persist_1200.json"));
        QString pErr;
        CHECK(win.savePresetToFile(legacyPresetPath, &pErr));
        QFile pf(legacyPresetPath);
        CHECK(pf.open(QIODevice::ReadOnly));
        QJsonObject root = QJsonDocument::fromJson(pf.readAll()).object();
        pf.close();
        root.insert(QStringLiteral("persistenceMs"), 1200);
        CHECK(pf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        pf.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
        pf.close();
        CHECK(win.loadPresetFromFile(legacyPresetPath, &pErr));
        CHECK(plot->persistenceMs() == 500);
        plot->setPersistenceMs(0);
        CHECK(plot->persistenceMs() == 0);
    }

    // 9.2 Feed clean 10 kHz sine wave @ 2 MSa/s into CH0 ring buffer
    {
        auto &cd0 = model->channelWritable(0);
        cd0.sampleRate = 2000000.0;
        cd0.rangeVpp = 5.0;
        cd0.configuredRangeV = 5.0;
        cd0.probe = 1.0;
        cd0.cardRange = 0;
        cd0.displayVoltPerDiv = 1.5;
        cd0.displayOffsetV = 0.0;
        cd0.offlineData = false;
        model->setChannelEnabled(0, true);
        model->setChannelVisible(0, true);
        model->setTimeScaleMs(0.05);
        plot->setChannelMask(1u);
        plot->setFocusChannel(0);
        plot->setTimeScaleMs(0.05);
        plot->setTimeOffsetMs(0.0);

        const double k = VoltageConverter::makeK(cd0.rangeVpp, cd0.probe, cd0.cardRange);
        QVector<qint16> cleanBatch(16384, 0);
        for (int i = 0; i < 16384; ++i) {
            const double t = double(i) / cd0.sampleRate;
            const double v = 2.85 * std::sin(6.283185307179586 * 10000.0 * t);
            cleanBatch[i] = qint16(qBound(-32767.0, std::round(v / k), 32767.0));
        }
        cd0.ring->write(cleanBatch.constData(), 16384u);
        model->notifyDataArrived(1u, 0, cd0.ring->totalWritten());
    }
    QApplication::processEvents();

    // 9.3 On-trace measurement callout & auto Mask Pass/Fail
    plot->setMeasurementCallout(0, MeasureMetric::Vpp, true);
    CHECK(plot->hasMeasurementCallout());
    CHECK(plot->calloutChannel() == 0);
    CHECK(plot->calloutMetric() == MeasureMetric::Vpp);

    CHECK(plot->buildAutoMask(0, 0.18, 0.45));
    CHECK(plot->isMaskTestEnabled());
    CHECK(plot->maskTestStats().testedFrames >= 1ULL);
    CHECK(plot->maskTestStats().failedFrames == 0ULL);

    // Inject an explicit +4.85V spike inside the visible 0.5 ms tail viewport on CH0 to trigger a Mask Limit Violation (FAIL)!
    {
        auto &cd0 = model->channelWritable(0);
        const double k = VoltageConverter::makeK(cd0.rangeVpp, cd0.probe, cd0.cardRange);
        QVector<qint16> spikeBatch(16384, 0);
        for (int i = 0; i < 16384; ++i) {
            const double t = double(i) / cd0.sampleRate;
            double v = 2.85 * std::sin(6.283185307179586 * 10000.0 * t);
            if (i >= 15860 && i <= 15910) v = 4.85;
            spikeBatch[i] = qint16(qBound(-32767.0, std::round(v / k), 32767.0));
        }
        cd0.ring->write(spikeBatch.constData(), 16384u);
        model->notifyDataArrived(1u, 0, cd0.ring->totalWritten());
    }
    QApplication::processEvents();
    CHECK(plot->maskTestStats().failedFrames >= 1ULL);
    CHECK(plot->maskTestStats().failedPoints >= 1ULL);

    plot->setMeasurementCallout(0, MeasureMetric::RiseTime, true);
    CHECK(!plot->grab().isNull());
    plot->setMeasurementCallout(0, MeasureMetric::Freq, true);
    CHECK(!plot->grab().isNull());
    plot->setMeasurementCallout(0, MeasureMetric::Vpp, true);

    // 9.4 Non-blocking Popovers & Toast Notification smoke test
    {
        ChannelQuickPopup chPop;
        chPop.openForChannel(model, 0, true, QRect(200, 600, 120, 24));
        CHECK(chPop.isVisible());
        chPop.hide();

        AddChannelQuickPopup addPop;
        addPop.openForModel(model, 8, plot->channelMask(), true, QRect(340, 600, 28, 24));
        CHECK(addPop.isVisible());
        addPop.hide();

        ScopeToast::showToast(&win, QStringLiteral("自动化测试通知"), ScopeToast::Level::Success, 200);
    }

    // 9.5 Standalone HTML5 Engineering Test Report Generation
    const QString htmlPath = QDir(tmp.path()).filePath(QStringLiteral("flagship_report.html"));
    QString err;
    CHECK(win.exportHtmlReportToFile(htmlPath, &err));
    QFile rf(htmlPath);
    CHECK(rf.open(QIODevice::ReadOnly));
    const QByteArray htmlBytes = rf.readAll();
    CHECK(htmlBytes.size() > 10000);
    CHECK(htmlBytes.contains("<!DOCTYPE html>"));
    CHECK(htmlBytes.contains("data:image/png;base64,"));
    CHECK(htmlBytes.contains("@media print"));
    CHECK(htmlBytes.contains("Mask"));
    CHECK(htmlBytes.contains("FAIL"));
    CHECK(htmlBytes.contains("2 MSa/s"));
    CHECK(!htmlBytes.contains("100%%"));
}

// ============================================================================
// 10. Six-Protocol Standard NI TDMS Showcase Suite Generation & Auto-Decode Test
// ============================================================================
quint16 calcModbusCrc16Test(const QVector<quint8> &bytes)
{
    quint16 crc = 0xFFFFu;
    for (quint8 b : bytes) {
        crc ^= quint16(b);
        for (int i = 0; i < 8; ++i)
            crc = (crc & 1u) ? quint16((crc >> 1) ^ 0xA001u) : quint16(crc >> 1);
    }
    return crc;
}

bool writeProtocolShowcaseTdms(const QString &filePath,
                               const QString &title,
                               const QString &busKey,
                               const QJsonObject &decodeCfg,
                               double sampleRateHz,
                               const QStringList &aliases,
                               const QVector<QVector<double>> &physChs,
                               const QVector<double> &vdivs,
                               const QVector<double> &voffs)
{
    if (physChs.isEmpty() || physChs.first().isEmpty()) return false;
    const int nCh = physChs.size();
    const int nPts = physChs.first().size();

    QVector<TdmsChannelDef> defs;
    QVector<QVector<qint16>> rawBufs(nCh);
    QVector<const qint16 *> rawPtrs;
    defs.reserve(nCh);
    rawPtrs.reserve(nCh);

    for (int c = 0; c < nCh; ++c) {
        double maxAbs = 1.0;
        for (double v : physChs.at(c))
            maxAbs = qMax(maxAbs, std::fabs(v));
        const double rangeV = (maxAbs <= 4.5) ? 5.0 : 10.0;
        const double slope = rangeV / 32768.0;

        rawBufs[c].resize(nPts);
        for (int i = 0; i < nPts; ++i)
            rawBufs[c][i] = qint16(qBound(-32767.0, std::round(physChs.at(c).at(i) / slope), 32767.0));
        rawPtrs.append(rawBufs[c].constData());

        TdmsChannelDef def;
        def.name = QStringLiteral("CH%1").arg(c);
        def.unitString = QStringLiteral("V");
        def.sampleType = TdmsSampleType::Int16;
        def.sampleRateHz = sampleRateHz;
        def.scaleVPerLsb = slope;
        def.offsetV = 0.0;
        def.applyNiLinearScale = true;
        def.extraProps.append(TdmsProperty::fromInt32(QStringLiteral("channel_index"), c));
        def.extraProps.append(TdmsProperty::fromDouble(QStringLiteral("range_vpp"), rangeV));
        def.extraProps.append(TdmsProperty::fromDouble(QStringLiteral("probe"), 1.0));
        def.extraProps.append(TdmsProperty::fromUInt32(QStringLiteral("card_range"), 0u));
        if (c < aliases.size() && !aliases.at(c).isEmpty())
            def.extraProps.append(TdmsProperty::fromString(QStringLiteral("channel_alias"), aliases.at(c)));
        if (c < vdivs.size() && vdivs.at(c) > 0.0)
            def.extraProps.append(TdmsProperty::fromDouble(QStringLiteral("wd_display_vdiv"), vdivs.at(c)));
        if (c < voffs.size())
            def.extraProps.append(TdmsProperty::fromDouble(QStringLiteral("wd_display_offset_v"), voffs.at(c)));
        defs.append(def);
    }

    TdmsFileMeta meta;
    meta.title = title;
    meta.author = QStringLiteral("WDScope V4 Protocol Showcase");
    meta.boardModel = (sampleRateHz > 1000000.0) ? QStringLiteral("WD7104") : QStringLiteral("WD6522");
    meta.extraProps.append(TdmsProperty::fromString(QStringLiteral("wd_decode_bus"), busKey));
    meta.extraProps.append(TdmsProperty::fromString(
        QStringLiteral("wd_decode_json"),
        QString::fromUtf8(QJsonDocument(decodeCfg).toJson(QJsonDocument::Compact))));

    TdmsWriter writer;
    QString err;
    if (!writer.open(filePath, meta, QStringLiteral("Waveforms"), defs, &err)) return false;
    if (!writer.writeInt16Segment(rawPtrs, quint64(nPts), &err)) return false;
    return writer.close(&err);
}

void testAndGenerateSixProtocolTdmsShowcase()
{
    std::printf("--- 10. Six-Protocol NI TDMS Showcase Suite Generation & Auto-Decode Round-Trip ---\n");
    QTemporaryDir tmp;
    CHECK(tmp.isValid());
    const QString envOut = qEnvironmentVariable("GENERATE_PROTOCOL_SAMPLES_DIR").trimmed();
    const QString outDir = envOut.isEmpty() ? tmp.path() : envOut;
    QDir().mkpath(outDir);

    // 1) 01_UART_ModbusRTU_115200.tdms (2 MSa/s)
    const QString fUart = QDir(outDir).filePath(QStringLiteral("01_UART_ModbusRTU_115200.tdms"));
    {
        const double sr = 2000000.0;
        const double spb = sr / 115200.0;
        QVector<double> tx;
        auto pushIdleUs = [&](double us) {
            const int n = qMax(4, int(std::lround(us * 1e-6 * sr)));
            for (int i = 0; i < n; ++i) tx.append(3.3);
        };
        auto pushPacket = [&](QVector<quint8> pdu, bool badCrc) {
            quint16 crc = calcModbusCrc16Test(pdu);
            if (badCrc) crc ^= 0xFFFFu;
            pdu.append(quint8(crc & 0xFFu));
            pdu.append(quint8((crc >> 8) & 0xFFu));
            double acc = double(tx.size());
            auto pushBit = [&](bool hi) {
                acc += spb;
                const int target = int(std::lround(acc));
                while (tx.size() < target) tx.append(hi ? 3.3 : 0.0);
            };
            for (quint8 byte : pdu) {
                pushBit(false); // start
                for (int b = 0; b < 8; ++b) pushBit(((byte >> b) & 1u) != 0);
                pushBit(true);  // stop
                pushBit(true);  // 1-bit inter-char margin
            }
            pushIdleUs(600.0); // > 3.5 char Modbus RTU silent gap
        };
        pushIdleUs(300.0);
        pushPacket({0x01, 0x03, 0x00, 0x10, 0x00, 0x02}, false);               // Read Holding Regs 0x0010..0x0011
        pushPacket({0x01, 0x03, 0x04, 0x09, 0xC4, 0x01, 0xF4}, false);         // Resp: [2500, 500]
        pushPacket({0x01, 0x06, 0x00, 0x20, 0x03, 0xE8}, false);               // Write Single Reg 0x0020 = 1000
        pushPacket({0x01, 0x06, 0x00, 0x20, 0x03, 0xE8}, false);               // Echo Resp
        pushPacket({0x02, 0x03, 0x00, 0x00, 0x00, 0x01}, /*badCrc=*/true);     // Injected CRC16 Error

        QJsonObject cfg;
        cfg.insert(QStringLiteral("protocol"), 0);
        cfg.insert(QStringLiteral("chA"), 0);
        cfg.insert(QStringLiteral("baudRate"), 115200);
        cfg.insert(QStringLiteral("dataBits"), 8);
        cfg.insert(QStringLiteral("parity"), 0);
        cfg.insert(QStringLiteral("stopBits"), 1.0);
        cfg.insert(QStringLiteral("thresholdV"), 1.65);
        cfg.insert(QStringLiteral("packetGapChars"), 3.5);
        cfg.insert(QStringLiteral("decodeModbusRtu"), true);
        CHECK(writeProtocolShowcaseTdms(fUart, QStringLiteral("UART / Modbus RTU 115200 bps"),
                                        QStringLiteral("serial"), cfg, sr,
                                        {QStringLiteral("Modbus_UART")}, {tx}, {1.0}, {-1.5}));
    }

    // 2) 02_SPI_4Wire_Mode0_1MHz.tdms (10 MSa/s, 4 stacked lanes)
    const QString fSpi = QDir(outDir).filePath(QStringLiteral("02_SPI_4Wire_Mode0_1MHz.tdms"));
    {
        const double sr = 10000000.0;
        const int halfClk = 5; // 1 MHz SCLK @ 10 MSa/s
        QVector<double> sclk, mosi, miso, csn;
        auto pushState = [&](bool clk, bool mo, bool mi, bool cs, int n) {
            for (int i = 0; i < n; ++i) {
                sclk.append(clk ? 3.3 : 0.0);
                mosi.append(mo ? 3.3 : 0.0);
                miso.append(mi ? 3.3 : 0.0);
                csn.append(cs ? 3.3 : 0.0);
            }
        };
        auto pushTx = [&](const QVector<quint8> &txB, const QVector<quint8> &rxB) {
            pushState(false, false, false, false, halfClk * 3); // CS# assert setup
            const int len = qMin(txB.size(), rxB.size());
            for (int i = 0; i < len; ++i) {
                for (int b = 7; b >= 0; --b) {
                    const bool mo = ((txB[i] >> b) & 1u) != 0;
                    const bool mi = ((rxB[i] >> b) & 1u) != 0;
                    pushState(false, mo, mi, false, halfClk);
                    pushState(true,  mo, mi, false, halfClk);
                }
                pushState(false, false, false, false, halfClk * 2);
            }
            pushState(false, false, false, true, halfClk * 14); // CS# deassert idle
        };
        pushState(false, false, false, true, halfClk * 12);
        pushTx({0x9F, 0x00, 0x00, 0x00}, {0xFF, 0xEF, 0x40, 0x18});             // Read JEDEC Flash ID
        pushTx({0x02, 0x00, 0x10, 0xA5, 0x5A, 0x3C}, {0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00}); // Page Write
        pushTx({0x05, 0x00}, {0xFF, 0x01});                                     // Read Status Reg (BUSY=1)

        QJsonObject cfg;
        cfg.insert(QStringLiteral("sclkCh"), 0);
        cfg.insert(QStringLiteral("mosiCh"), 1);
        cfg.insert(QStringLiteral("misoCh"), 2);
        cfg.insert(QStringLiteral("csCh"), 3);
        cfg.insert(QStringLiteral("cpol"), 0);
        cfg.insert(QStringLiteral("cpha"), 0);
        cfg.insert(QStringLiteral("wordBits"), 8);
        cfg.insert(QStringLiteral("bitOrder"), 1); // MSB First
        cfg.insert(QStringLiteral("csActiveLow"), true);
        cfg.insert(QStringLiteral("thresholdV"), 1.65);
        CHECK(writeProtocolShowcaseTdms(
            fSpi, QStringLiteral("SPI 4-Wire Mode 0 1 MHz"), QStringLiteral("spi"), cfg, sr,
            {QStringLiteral("SPI_SCLK"), QStringLiteral("SPI_MOSI"), QStringLiteral("SPI_MISO"), QStringLiteral("SPI_CS#")},
            {sclk, mosi, miso, csn},
            {3.5, 3.5, 3.5, 3.5},
            {6.0, 1.5, -3.0, -7.5}));
    }

    // 3) 03_I2C_100kHz_7bit_10bit_NACK.tdms (2 MSa/s, 2 stacked lanes)
    const QString fI2c = QDir(outDir).filePath(QStringLiteral("03_I2C_100kHz_7bit_10bit_NACK.tdms"));
    {
        const double sr = 2000000.0;
        QVector<BusProtocolDecoders::I2cSynthTx> txs;
        BusProtocolDecoders::I2cSynthTx t1;
        t1.address = 0x50; t1.isRead = false; t1.data = {0x00, 0x20}; t1.repeatedStartAfter = true;
        txs.append(t1);
        BusProtocolDecoders::I2cSynthTx t2;
        t2.address = 0x50; t2.isRead = true; t2.data = {0x48, 0x65, 0x6C, 0x6C};
        txs.append(t2);
        BusProtocolDecoders::I2cSynthTx t3;
        t3.address = 0x1A5; t3.is10Bit = true; t3.isRead = false; t3.data = {0x0F, 0xFF};
        txs.append(t3);
        BusProtocolDecoders::I2cSynthTx t4;
        t4.address = 0x77; t4.isRead = false; t4.nackAddress = true; // Missing slave NACK error
        txs.append(t4);

        QVector<double> scl, sda;
        BusProtocolDecoders::synthesizeI2cWaveform(txs, 100000.0, sr, scl, sda, 3.3, 0.0);

        QJsonObject cfg;
        cfg.insert(QStringLiteral("sclCh"), 0);
        cfg.insert(QStringLiteral("sdaCh"), 1);
        cfg.insert(QStringLiteral("sclThreshV"), 1.65);
        cfg.insert(QStringLiteral("sdaThreshV"), 1.65);
        cfg.insert(QStringLiteral("hysteresisV"), 0.20);
        CHECK(writeProtocolShowcaseTdms(
            fI2c, QStringLiteral("I2C 100 kHz (7-bit + ReSTART + 10-bit + NACK)"), QStringLiteral("i2c"), cfg, sr,
            {QStringLiteral("I2C_SCL"), QStringLiteral("I2C_SDA")},
            {scl, sda}, {2.5, 2.5}, {3.0, -4.5}));
    }

    // 4) 04_CAN_500kbps_Std_Ext_DBC.tdms + 04_CAN_Vehicle_Signals.dbc (5 MSa/s)
    const QString fCan = QDir(outDir).filePath(QStringLiteral("04_CAN_500kbps_Std_Ext_DBC.tdms"));
    const QString fDbc = QDir(outDir).filePath(QStringLiteral("04_CAN_Vehicle_Signals.dbc"));
    {
        QFile dbcFile(fDbc);
        CHECK(dbcFile.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text));
        dbcFile.write(
            "VERSION \"1.0\"\n\n"
            "BO_ 291 EngineStatus: 4 ECU_Engine\n"
            " SG_ EngineRPM : 0|16@1+ (0.25,0) [0|8000] \"rpm\" Vector__XXX\n"
            " SG_ CoolantTemp : 16|8@1+ (1,-40) [-40|215] \"degC\" Vector__XXX\n"
            " SG_ ThrottlePos : 24|8@1+ (0.4,0) [0|100] \"%\" Vector__XXX\n\n"
            "BO_ 2566844672 CCVS1_VehicleSpeed: 4 ECU_Vehicle\n"
            " SG_ WheelSpeed : 8|16@1+ (0.00390625,0) [0|250] \"km/h\" Vector__XXX\n"
        );
        dbcFile.close();

        const double sr = 5000000.0;
        QVector<BusProtocolDecoders::CanSynthFrame> frames;
        // 0x123 (291): RPM=2450 (9800=0x2648 LE -> 48 26), Temp=88C (128=0x80), Throttle=36% (90=0x5A)
        BusProtocolDecoders::CanSynthFrame f1;
        f1.id = 0x123; f1.extended = false; f1.data = {0x48, 0x26, 0x80, 0x5A};
        frames.append(f1);
        // 0x18FEF100 (Ext 29-bit -> DBC ID 0x80000000 | 0x18FEF100 = 2566844672): Speed=96.5 km/h (24704=0x6080 LE at byte 1..2)
        BusProtocolDecoders::CanSynthFrame f2;
        f2.id = 0x18FEF100u; f2.extended = true; f2.data = {0x00, 0x80, 0x60, 0x00};
        frames.append(f2);
        // Remote frame RTR
        BusProtocolDecoders::CanSynthFrame f3;
        f3.id = 0x321; f3.rtr = true; f3.dlc = 4;
        frames.append(f3);
        // Injected CRC15 Error frame
        BusProtocolDecoders::CanSynthFrame f4;
        f4.id = 0x555; f4.data = {0xDE, 0xAD}; f4.corruptCrc = true;
        frames.append(f4);

        QVector<double> canH, canL;
        BusProtocolDecoders::synthesizeCanWaveform(frames, 500000, sr, true, canH, canL);

        QJsonObject cfg;
        cfg.insert(QStringLiteral("differential"), true);
        cfg.insert(QStringLiteral("chA"), 0);
        cfg.insert(QStringLiteral("chB"), 1);
        cfg.insert(QStringLiteral("bitrate"), 500000);
        cfg.insert(QStringLiteral("samplePointPct"), 75.0);
        cfg.insert(QStringLiteral("thresholdV"), 0.90);
        cfg.insert(QStringLiteral("hysteresisV"), 0.20);
        cfg.insert(QStringLiteral("invertLogic"), true);
        cfg.insert(QStringLiteral("enableDbc"), true);
        cfg.insert(QStringLiteral("dbcFileName"), QStringLiteral("04_CAN_Vehicle_Signals.dbc"));
        CHECK(writeProtocolShowcaseTdms(
            fCan, QStringLiteral("CAN 2.0A/2.0B 500 kbps + Vector DBC"), QStringLiteral("can"), cfg, sr,
            {QStringLiteral("CAN_H"), QStringLiteral("CAN_L")},
            {canH, canL}, {1.0, 1.0}, {-1.0, -4.0}));
    }

    // 5) 05_ARINC429_100kbps_Avionics_BNR.tdms (2 MSa/s)
    const QString fA429 = QDir(outDir).filePath(QStringLiteral("05_ARINC429_100kbps_Avionics_BNR.tdms"));
    {
        const double sr = 2000000.0;
        QVector<BusProtocolDecoders::Arinc429WordSpec> words;
        words.append({0203, 0, 35000u, 3, true, false}); // Baro Altitude
        words.append({0206, 0, 280u,   3, true, false}); // Computed Airspeed
        words.append({0205, 0, 785u,   3, true, false}); // Mach
        words.append({0324, 0, 1240u,  3, true, false}); // Pitch Angle
        words.append({0312, 1, 450u,   3, true, true});  // Ground Speed with Odd-Parity Error!

        QVector<double> chA, chB;
        BusProtocolDecoders::synthesizeArinc429Waveform(words, 100000, sr, true, chA, chB);

        QJsonObject cfg;
        cfg.insert(QStringLiteral("differential"), true);
        cfg.insert(QStringLiteral("chA"), 0);
        cfg.insert(QStringLiteral("chB"), 1);
        cfg.insert(QStringLiteral("bitrate"), 100000);
        cfg.insert(QStringLiteral("highThreshV"), 3.0);
        cfg.insert(QStringLiteral("lowThreshV"), -3.0);
        cfg.insert(QStringLiteral("hysteresisV"), 0.5);
        cfg.insert(QStringLiteral("oddParity"), true);
        cfg.insert(QStringLiteral("decodeEngineeringUnits"), true);
        CHECK(writeProtocolShowcaseTdms(
            fA429, QStringLiteral("ARINC 429 100 kbps Avionics BNR"), QStringLiteral("arinc429"), cfg, sr,
            {QStringLiteral("A429_A(+)"), QStringLiteral("A429_B(-)")},
            {chA, chB}, {5.0, 5.0}, {7.5, -7.5}));
    }

    // 6) 06_MIL_STD_1553B_1Mbps_BC_RT.tdms (20 MSa/s)
    const QString f1553 = QDir(outDir).filePath(QStringLiteral("06_MIL_STD_1553B_1Mbps_BC_RT.tdms"));
    {
        const double sr = 20000000.0;
        using BusProtocolDecoders::Mil1553WordKind;
        using BusProtocolDecoders::Mil1553WordSpec;
        using BusProtocolDecoders::packMil1553Command;
        QVector<Mil1553WordSpec> words;
        // Tx 1: BC -> RT5 Receive 2 words, normal 6.0 us RT5 Status response
        words.append({Mil1553WordKind::Command, packMil1553Command(5, false, 2, 2), false, false, 0.0});
        words.append({Mil1553WordKind::Data,    0x1234u, false, false, 0.0});
        words.append({Mil1553WordKind::Data,    0x5678u, false, false, 6.0});
        words.append({Mil1553WordKind::Status,  quint16(5u << 11), false, false, 24.0});
        // Tx 2: BC <- RT12 Transmit 2 words, normal 6.5 us RT12 Status + Data
        words.append({Mil1553WordKind::Command, packMil1553Command(12, true, 4, 2), false, false, 6.5});
        words.append({Mil1553WordKind::Status,  quint16(12u << 11), false, false, 0.0});
        words.append({Mil1553WordKind::Data,    0xCAFEu, false, false, 0.0});
        words.append({Mil1553WordKind::Data,    0xBEEFu, false, false, 24.0});
        // Tx 3: BC -> RT9 Receive 1 word, 16.0 us RT9 Response Timeout (>12 us spec limit!)
        words.append({Mil1553WordKind::Command, packMil1553Command(9, false, 1, 1), false, false, 0.0});
        words.append({Mil1553WordKind::Data,    0xABCDu, false, false, 16.0});
        words.append({Mil1553WordKind::Status,  quint16(9u << 11), false, false, 24.0});
        // Injected Parity Error Command
        words.append({Mil1553WordKind::Command, packMil1553Command(3, true, 1, 1), true, false, 10.0});

        QVector<double> busP, busN;
        BusProtocolDecoders::synthesizeMil1553Waveform(words, 1000000, sr, true, busP, busN);

        QJsonObject cfg;
        cfg.insert(QStringLiteral("differential"), true);
        cfg.insert(QStringLiteral("chA"), 0);
        cfg.insert(QStringLiteral("chB"), 1);
        cfg.insert(QStringLiteral("bitrate"), 1000000);
        cfg.insert(QStringLiteral("highThreshV"), 2.0);
        cfg.insert(QStringLiteral("lowThreshV"), -2.0);
        cfg.insert(QStringLiteral("hysteresisV"), 0.3);
        cfg.insert(QStringLiteral("checkTransactionRules"), true);
        CHECK(writeProtocolShowcaseTdms(
            f1553, QStringLiteral("MIL-STD-1553B 1 Mbps BC-RT Transaction & Timing Audit"),
            QStringLiteral("mil1553"), cfg, sr,
            {QStringLiteral("1553B_BusA(+)"), QStringLiteral("1553B_BusA(-)")},
            {busP, busN}, {4.0, 4.0}, {6.0, -6.0}));
    }

    if (!envOut.isEmpty()) {
        QFile readme(QDir(outDir).filePath(QStringLiteral("README_协议波形使用说明.txt")));
        if (readme.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
            readme.write(
                "6 大工业/车载/航电总线标准 NI TDMS 测试波形包\n"
                "============================================================\n"
                "使用方法（零手动配置，一键打开自动解码）：\n"
                "  1. 打开「加固型分布式存储示波器.exe」或「加固型存储示波器_本机直连版.exe」\n"
                "  2. 点击顶部菜单「文件 -> 打开波形/记录回放...」（或快捷键 Ctrl+O）\n"
                "  3. 选择本目录下任意一个 .tdms 波形文件：\n"
                "     - 01_UART_ModbusRTU_115200.tdms      : Modbus RTU 0x03/0x06 读写寄存器帧 + 1 帧 CRC16 错误\n"
                "     - 02_SPI_4Wire_Mode0_1MHz.tdms       : 四线 SPI (SCLK/MOSI/MISO/CS#) Flash ID 与页写入事务\n"
                "     - 03_I2C_100kHz_7bit_10bit_NACK.tdms : I2C 7-bit 复合读写(ReSTART) + 10-bit 寻址 + 1 帧地址 NACK\n"
                "     - 04_CAN_500kbps_Std_Ext_DBC.tdms    : CAN 2.0A/2.0B + 同目录 04_CAN_Vehicle_Signals.dbc 转速/水温/车速解包 + 1 帧 CRC15 错误\n"
                "     - 05_ARINC429_100kbps_Avionics_BNR.tdms : ARINC 429 双极性归零码 + 气压高度/空速/马赫/俯仰角工程量 + 1 帧奇偶错误\n"
                "     - 06_MIL_STD_1553B_1Mbps_BC_RT.tdms  : 1553B 曼彻斯特 II + BC<->RT 6us 正常响应 / 16us 超时审计 + 1 帧奇偶错误\n"
                "  4. 打开后软件会自动分离多通道轨道、自动弹出对应协议解码面板并在波形上叠加彩色字段气泡；\n"
                "     单击底部解码表任意一行（或勾选「仅错误」），波形会自动居中放大到该帧比特跳变位置。\n"
            );
            readme.close();
        }
    }

    // End-to-end verification: open all 6 TDMS files in MainWindow and verify auto-decode rows > 0!
    auto *backend = new LocalPcieBackend(nullptr);
    backend->setLocalStorageRoot(tmp.path());
    backend->setCustomBoardProbe([]() { return LocalBoardProbeResult{}; });
    MainWindow win(nullptr, MainWindow::Edition::LocalPcie, backend);
    win.resize(1480, 880);

    auto waitRows = [&](ProtocolBusKind expectedBus, int minRows) -> bool {
        QElapsedTimer et;
        et.start();
        while (et.elapsed() < 2500) {
            QApplication::processEvents();
            auto *pc = win.protocolController();
            auto *pp = win.replayProtocolPanel();
            auto *m = (pp && pp->tableView()) ? pp->tableView()->model() : nullptr;
            if (pc && pc->activeBus() == expectedBus && m && m->rowCount() >= minRows)
                return true;
            QThread::msleep(15);
        }
        return false;
    };

    QString err;
    CHECK(win.openReplayFile(fUart, &err));
    CHECK(waitRows(ProtocolBusKind::Serial, 5));

    CHECK(win.openReplayFile(fSpi, &err));
    CHECK(waitRows(ProtocolBusKind::Spi, 3));

    CHECK(win.openReplayFile(fI2c, &err));
    CHECK(waitRows(ProtocolBusKind::I2c, 4));

    CHECK(win.openReplayFile(fCan, &err));
    CHECK(waitRows(ProtocolBusKind::Can, 4));

    CHECK(win.openReplayFile(fA429, &err));
    CHECK(waitRows(ProtocolBusKind::Arinc429, 5));

    CHECK(win.openReplayFile(f1553, &err));
    CHECK(waitRows(ProtocolBusKind::Mil1553, 12));
}

} // namespace

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    QApplication app(argc, argv);
    if (!qEnvironmentVariableIsEmpty("QA_SCREENSHOT_DIR"))
        ScopeTheme::applyIndustrialTheme(app);

    testI2cDecoder();
    testCanDecoder();
    testArinc429Decoder();
    testMil1553Decoder();
    testPanelFilteringExportAndDockPages();
    testHighLevelSemanticsHla();
    testOutOfCoreWddecMonitorSoftTriggerAndNyquist();
    testMainWindowTdmsAndJsonPresetRoundTrip();
    testFlagshipUiMaskSiCalloutAndReport();
    testAndGenerateSixProtocolTdmsShowcase();

    std::printf("\n========================================\n");
    std::printf("Bus Decoders Tests: %d PASSED, %d FAILED\n", g_pass, g_fail);
    std::printf("========================================\n");
    return g_fail == 0 ? 0 : 1;
}
