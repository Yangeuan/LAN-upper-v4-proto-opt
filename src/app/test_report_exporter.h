#ifndef TEST_REPORT_EXPORTER_H
#define TEST_REPORT_EXPORTER_H

#include "scope_dsp.h"

#include <QImage>
#include <QString>
#include <QStringList>
#include <QVector>

struct TestReportChannelRow {
    QString channelLabel;
    QString colorHex;
    QString scalePerDiv;
    QString offsetText;
    QString coupling;
    QString probe;
    QString bandwidth;
};

struct TestReportMeasureRow {
    QString channelLabel;
    QString colorHex;
    QString unit = QStringLiteral("V");
    ScopeMeasureResult result;
};

struct TestReportMaskSummary {
    bool enabled = false;
    QString sourceChannel;
    QString toleranceText;
    quint64 testedFrames = 0;
    quint64 failedFrames = 0;
    quint64 failedPoints = 0;
};

struct TestReportProtocolSummary {
    bool active = false;
    QString busName;
    quint64 totalFrames = 0;
    quint64 errorFrames = 0;
    QStringList sampleFrameLines;
};

struct TestReportInput {
    QString reportTitle = QStringLiteral("加固型分布式存储示波器 · 测量分析测试报告");
    QString editionName;
    QString deviceSummary;
    QString sampleRateText;
    QString timebaseText;
    QString triggerSummary;
    QImage screenshot;
    QVector<TestReportChannelRow> channels;
    QVector<TestReportMeasureRow> measurements;
    TestReportMaskSummary mask;
    TestReportProtocolSummary protocol;
};

class TestReportExporter
{
public:
    static QByteArray buildHtmlUtf8(const TestReportInput &input);
    static bool writeHtmlToFile(const QString &filePath, const TestReportInput &input, QString *errOut = nullptr);
};

#endif // TEST_REPORT_EXPORTER_H
