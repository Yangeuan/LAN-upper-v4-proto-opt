#include "test_report_exporter.h"

#include <QBuffer>
#include <QDateTime>
#include <QHostInfo>
#include <QSaveFile>

namespace {

QString htmlEsc(const QString &s)
{
    QString out = s;
    out.replace(QLatin1Char('&'), QStringLiteral("&amp;"));
    out.replace(QLatin1Char('<'), QStringLiteral("&lt;"));
    out.replace(QLatin1Char('>'), QStringLiteral("&gt;"));
    out.replace(QLatin1Char('"'), QStringLiteral("&quot;"));
    return out;
}

QString fmtMetric(const ScopeMeasureResult &r, MeasureMetric m, const QString &unit)
{
    if (!r.valid) return QStringLiteral("—");
    bool ok = false;
    const double val = r.metricValue(m, &ok);
    if (!ok) return QStringLiteral("—");
    switch (m) {
    case MeasureMetric::Freq:
        return ScopeDsp::formatSiValue(val, QStringLiteral("Hz"), 4);
    case MeasureMetric::Period:
    case MeasureMetric::PosWidth:
    case MeasureMetric::NegWidth:
    case MeasureMetric::RiseTime:
    case MeasureMetric::FallTime:
        return ScopeDsp::formatSiValue(val, QStringLiteral("s"), 4);
    case MeasureMetric::Duty:
    case MeasureMetric::Overshoot:
        return QStringLiteral("%1%").arg(val, 0, 'f', 2);
    default:
        return ScopeDsp::formatSiValue(val, unit.isEmpty() ? QStringLiteral("V") : unit, 4);
    }
}

} // namespace

QByteArray TestReportExporter::buildHtmlUtf8(const TestReportInput &input)
{
    QString imgDataUri;
    if (!input.screenshot.isNull()) {
        QByteArray pngBytes;
        QBuffer buf(&pngBytes);
        if (buf.open(QIODevice::WriteOnly) && input.screenshot.save(&buf, "PNG")) {
            imgDataUri = QStringLiteral("data:image/png;base64,") +
                         QString::fromLatin1(pngBytes.toBase64());
        }
    }

    const QString genTime = QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
    const QString hostName = QHostInfo::localHostName();

    QString html;
    html.reserve(32768 + imgDataUri.size());
    html += QStringLiteral(
        "<!DOCTYPE html>\n<html lang=\"zh-CN\">\n<head>\n<meta charset=\"utf-8\">\n"
        "<title>%1</title>\n"
        "<style>\n"
        ":root { --bg:#070B12; --card:#0E1623; --bd:#22344A; --fg:#E2EBF5; --muted:#8CA3BC; --acc:#38BDF8; --ok:#10B981; --err:#EF4444; }\n"
        "* { box-sizing:border-box; }\n"
        "body { margin:0; padding:28px 36px; background:var(--bg); color:var(--fg); font-family:\"Microsoft YaHei UI\",\"Segoe UI\",sans-serif; font-size:13px; line-height:1.55; }\n"
        ".container { max-width:1240px; margin:0 auto; }\n"
        ".hdr { display:flex; justify-content:space-between; align-items:flex-end; border-bottom:2px solid var(--acc); padding-bottom:14px; margin-bottom:20px; }\n"
        ".hdr h1 { margin:0; font-size:21px; color:#F8FAFC; letter-spacing:0.5px; }\n"
        ".hdr .sub { color:var(--acc); font-size:12px; font-weight:600; margin-top:3px; }\n"
        ".hdr .meta { text-align:right; color:var(--muted); font-family:Consolas,monospace; font-size:12px; }\n"
        ".kpi-grid { display:grid; grid-template-columns:repeat(4,1fr); gap:12px; margin-bottom:20px; }\n"
        ".kpi { background:var(--card); border:1px solid var(--bd); border-left:3px solid var(--acc); border-radius:6px; padding:10px 14px; }\n"
        ".kpi .k { color:var(--muted); font-size:11px; }\n"
        ".kpi .v { font-family:Consolas,monospace; font-size:14px; font-weight:700; color:#F8FAFC; margin-top:3px; }\n"
        ".section { background:var(--card); border:1px solid var(--bd); border-radius:8px; padding:16px 18px; margin-bottom:18px; }\n"
        ".section h2 { margin:0 0 12px 0; font-size:14px; color:#F1F5F9; border-left:3px solid var(--acc); padding-left:9px; }\n"
        ".shot-wrap { background:#04070C; border:1px solid #1E2E42; border-radius:6px; overflow:hidden; text-align:center; }\n"
        ".shot-wrap img { max-width:100%; height:auto; display:block; margin:0 auto; }\n"
        "table { width:100%; border-collapse:collapse; font-size:12px; }\n"
        "th, td { padding:7px 10px; border-bottom:1px solid #1A283A; text-align:left; font-family:Consolas,\"Microsoft YaHei UI\",monospace; }\n"
        "th { background:#131E2F; color:#9FB5CC; font-weight:600; }\n"
        "tr:last-child td { border-bottom:none; }\n"
        ".dot { display:inline-block; width:9px; height:9px; border-radius:50%; margin-right:6px; vertical-align:middle; }\n"
        ".badge-ok { display:inline-block; padding:2px 8px; border-radius:4px; background:rgba(16,185,129,0.16); color:#34D399; border:1px solid #059669; font-weight:700; }\n"
        ".badge-fail { display:inline-block; padding:2px 8px; border-radius:4px; background:rgba(239,68,68,0.16); color:#F87171; border:1px solid #DC2626; font-weight:700; }\n"
        ".footer { text-align:center; color:var(--muted); font-size:11px; margin-top:22px; padding-top:12px; border-top:1px solid var(--bd); }\n"
        "@media print {\n"
        "  :root { --bg:#FFFFFF; --card:#F8FAFC; --bd:#CBD5E1; --fg:#0F172A; --muted:#475569; --acc:#0284C7; }\n"
        "  body { padding:8mm; }\n"
        "  .hdr h1, .kpi .v, .section h2 { color:#0F172A; }\n"
        "  th { background:#E2E8F0; color:#1E293B; }\n"
        "  th, td { border-bottom:1px solid #CBD5E1; }\n"
        "  .section { break-inside:avoid; }\n"
        "}\n"
        "</style>\n</head>\n<body>\n<div class=\"container\">\n").arg(htmlEsc(input.reportTitle));

    // Header
    html += QStringLiteral(
        "<div class=\"hdr\">\n"
        "  <div><h1>%1</h1><div class=\"sub\">云索科技 · %2</div></div>\n"
        "  <div class=\"meta\">生成时间：%3<br>测试终端：%4</div>\n"
        "</div>\n")
        .arg(htmlEsc(input.reportTitle),
             htmlEsc(input.editionName.isEmpty() ? QStringLiteral("精密数据采集与波形分析系统") : input.editionName),
             htmlEsc(genTime),
             htmlEsc(hostName));

    // KPI grid
    html += QStringLiteral(
        "<div class=\"kpi-grid\">\n"
        "  <div class=\"kpi\"><div class=\"k\">采集设备 / 数据源</div><div class=\"v\">%1</div></div>\n"
        "  <div class=\"kpi\"><div class=\"k\">采样率</div><div class=\"v\">%2</div></div>\n"
        "  <div class=\"kpi\"><div class=\"k\">水平时基</div><div class=\"v\">%3</div></div>\n"
        "  <div class=\"kpi\"><div class=\"k\">触发配置</div><div class=\"v\">%4</div></div>\n"
        "</div>\n")
        .arg(htmlEsc(input.deviceSummary.isEmpty() ? QStringLiteral("离线分析") : input.deviceSummary),
             htmlEsc(input.sampleRateText.isEmpty() ? QStringLiteral("—") : input.sampleRateText),
             htmlEsc(input.timebaseText.isEmpty() ? QStringLiteral("—") : input.timebaseText),
             htmlEsc(input.triggerSummary.isEmpty() ? QStringLiteral("自动 / 软件触发") : input.triggerSummary));

    // Screenshot
    if (!imgDataUri.isEmpty()) {
        html += QStringLiteral(
            "<div class=\"section\">\n"
            "  <h2>波形与频谱 / 总线综合视图</h2>\n"
            "  <div class=\"shot-wrap\"><img src=\"%1\" alt=\"Waveform Capture\"></div>\n"
            "</div>\n").arg(imgDataUri);
    }

    // Channel matrix
    if (!input.channels.isEmpty()) {
        html += QStringLiteral(
            "<div class=\"section\">\n"
            "  <h2>通道配置矩阵</h2>\n"
            "  <table><thead><tr><th>通道</th><th>垂直档位</th><th>基线偏置</th><th>耦合</th><th>探头倍率</th><th>带宽限制</th></tr></thead><tbody>\n");
        for (const auto &ch : input.channels) {
            html += QStringLiteral(
                "<tr><td><span class=\"dot\" style=\"background:%1;\"></span>%2</td>"
                "<td>%3</td><td>%4</td><td>%5</td><td>%6</td><td>%7</td></tr>\n")
                .arg(htmlEsc(ch.colorHex), htmlEsc(ch.channelLabel), htmlEsc(ch.scalePerDiv),
                     htmlEsc(ch.offsetText), htmlEsc(ch.coupling), htmlEsc(ch.probe), htmlEsc(ch.bandwidth));
        }
        html += QStringLiteral("  </tbody></table>\n</div>\n");
    }

    // Automatic measurements
    if (!input.measurements.isEmpty()) {
        html += QStringLiteral(
            "<div class=\"section\">\n"
            "  <h2>自动测量参数汇总</h2>\n"
            "  <table><thead><tr><th>通道</th><th>峰峰值 Vpp</th><th>有效值 RMS</th><th>均值 Mean</th>"
            "<th>最小值 Min</th><th>最大值 Max</th><th>频率 Freq</th><th>周期 Period</th>"
            "<th>占空比</th><th>上升时间 Tr</th><th>下降时间 Tf</th><th>过冲</th></tr></thead><tbody>\n");
        for (const auto &mr : input.measurements) {
            const auto &r = mr.result;
            const QString &u = mr.unit;
            html += QStringLiteral(
                "<tr><td><span class=\"dot\" style=\"background:%1;\"></span>%2</td>"
                "<td>%3</td><td>%4</td><td>%5</td><td>%6</td><td>%7</td>"
                "<td>%8</td><td>%9</td><td>%10</td><td>%11</td><td>%12</td><td>%13</td></tr>\n")
                .arg(htmlEsc(mr.colorHex), htmlEsc(mr.channelLabel),
                     htmlEsc(fmtMetric(r, MeasureMetric::Vpp, u)),
                     htmlEsc(fmtMetric(r, MeasureMetric::Rms, u)),
                     htmlEsc(fmtMetric(r, MeasureMetric::Mean, u)),
                     htmlEsc(fmtMetric(r, MeasureMetric::Min, u)),
                     htmlEsc(fmtMetric(r, MeasureMetric::Max, u)),
                     htmlEsc(fmtMetric(r, MeasureMetric::Freq, u)),
                     htmlEsc(fmtMetric(r, MeasureMetric::Period, u)),
                     htmlEsc(fmtMetric(r, MeasureMetric::Duty, u)),
                     htmlEsc(fmtMetric(r, MeasureMetric::RiseTime, u)),
                     htmlEsc(fmtMetric(r, MeasureMetric::FallTime, u)),
                     htmlEsc(fmtMetric(r, MeasureMetric::Overshoot, u)));
        }
        html += QStringLiteral("  </tbody></table>\n</div>\n");
    }

    // Optional Mask Pass/Fail section
    if (input.mask.enabled) {
        const quint64 passed = (input.mask.testedFrames >= input.mask.failedFrames)
            ? (input.mask.testedFrames - input.mask.failedFrames) : 0;
        const double passRate = (input.mask.testedFrames > 0)
            ? (100.0 * double(passed) / double(input.mask.testedFrames)) : 100.0;
        const bool allOk = (input.mask.failedFrames == 0);
        html += QStringLiteral(
            "<div class=\"section\">\n"
            "  <h2>模板越界合格判定 (Mask Limit Pass / Fail)</h2>\n"
            "  <table><thead><tr><th>判定结论</th><th>源通道</th><th>容差包络</th><th>总测试帧数</th><th>合格帧</th><th>越界失败帧</th><th>累计越界点数</th><th>通过率</th></tr></thead><tbody>\n"
            "  <tr><td><span class=\"%1\">%2</span></td><td>%3</td><td>%4</td><td>%5</td><td>%6</td><td>%7</td><td>%8</td><td>%9%</td></tr>\n"
            "  </tbody></table>\n</div>\n")
            .arg(allOk ? QStringLiteral("badge-ok") : QStringLiteral("badge-fail"),
                 allOk ? QStringLiteral("PASS 合格") : QStringLiteral("FAIL 越界"),
                 htmlEsc(input.mask.sourceChannel),
                 htmlEsc(input.mask.toleranceText),
                 QString::number(input.mask.testedFrames),
                 QString::number(passed),
                 QString::number(input.mask.failedFrames),
                 QString::number(input.mask.failedPoints),
                 QString::number(passRate, 'f', 2));
    }

    // Optional Eye Diagram section
    if (input.eye.active) {
        const QString maskCell = input.eye.maskEnabled
            ? QStringLiteral("<span class=\"%1\">%2</span>")
                  .arg(input.eye.maskPass ? QStringLiteral("badge-ok") : QStringLiteral("badge-fail"),
                       input.eye.maskPass ? QStringLiteral("PASS 合格")
                                          : QStringLiteral("FAIL (%1)").arg(input.eye.maskViolations))
            : QStringLiteral("未启用");
        html += QStringLiteral(
            "<div class=\"section\">\n"
            "  <h2>眼图分析摘要 (%1)</h2>\n"
            "  <table><thead><tr><th>眼高</th><th>眼宽</th><th>抖动 Pk-Pk / RMS</th><th>交叉点</th>"
            "<th>Q 因子</th><th>SNR</th><th>恢复速率</th><th>叠加迹数</th><th>六边形模板</th></tr></thead><tbody>\n"
            "  <tr><td>%2</td><td>%3</td><td>%4</td><td>%5</td><td>%6</td><td>%7</td><td>%8</td><td>%9</td><td>%10</td></tr>\n"
            "  </tbody></table>\n</div>\n")
            .arg(htmlEsc(input.eye.sourceLabel),
                 htmlEsc(input.eye.eyeHeightText),
                 htmlEsc(input.eye.eyeWidthText),
                 htmlEsc(input.eye.jitterText),
                 htmlEsc(input.eye.crossingText),
                 htmlEsc(input.eye.qFactorText),
                 htmlEsc(input.eye.snrText),
                 htmlEsc(input.eye.bitRateText),
                 QString::number(input.eye.totalTraces),
                 maskCell);
    }

    // Optional Protocol Decode section
    if (input.protocol.active) {
        html += QStringLiteral(
            "<div class=\"section\">\n"
            "  <h2>总线协议解码摘要 (%1)</h2>\n"
            "  <p style=\"margin:0 0 10px 0; color:var(--muted); font-family:Consolas,monospace;\">"
            "累计解码帧/事务：<b>%2</b> &nbsp;|&nbsp; 协议错误帧：<b style=\"color:%3;\">%4</b></p>\n")
            .arg(htmlEsc(input.protocol.busName),
                 QString::number(input.protocol.totalFrames),
                 input.protocol.errorFrames > 0 ? QStringLiteral("#F87171") : QStringLiteral("#34D399"),
                 QString::number(input.protocol.errorFrames));
        if (!input.protocol.sampleFrameLines.isEmpty()) {
            html += QStringLiteral("  <table><thead><tr><th>代表性解码报文样本</th></tr></thead><tbody>\n");
            for (const QString &ln : input.protocol.sampleFrameLines)
                html += QStringLiteral("  <tr><td>%1</td></tr>\n").arg(htmlEsc(ln));
            html += QStringLiteral("  </tbody></table>\n");
        }
        html += QStringLiteral("</div>\n");
    }

    html += QStringLiteral(
        "<div class=\"footer\">本报告由 加固型分布式存储示波器 自动生成 · 支持浏览器直接查看或 Ctrl+P 导出矢量 PDF 档案</div>\n"
        "</div>\n</body>\n</html>\n");
    return html.toUtf8();
}

bool TestReportExporter::writeHtmlToFile(const QString &filePath, const TestReportInput &input, QString *errOut)
{
    if (filePath.trimmed().isEmpty()) {
        if (errOut) *errOut = QStringLiteral("报告路径为空");
        return false;
    }
    const QByteArray bytes = buildHtmlUtf8(input);
    QSaveFile sf(filePath);
    if (!sf.open(QIODevice::WriteOnly)) {
        if (errOut) *errOut = sf.errorString();
        return false;
    }
    if (sf.write(bytes) != bytes.size() || !sf.commit()) {
        if (errOut) *errOut = sf.errorString();
        return false;
    }
    return true;
}
