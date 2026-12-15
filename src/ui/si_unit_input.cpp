#include "si_unit_input.h"

#include <QLineEdit>
#include <QRegularExpression>
#include <cmath>

namespace SiUnitParser {

namespace {

double prefixMultiplier(QChar c, bool *matched)
{
    if (matched) *matched = true;
    const ushort u = c.unicode();
    switch (u) {
    case 'p': return 1e-12;
    case 'n': return 1e-9;
    case 'u':
    case 0x00B5: // µ
    case 0x03BC: // Greek mu
        return 1e-6;
    case 'm': return 1e-3;
    case 'k':
    case 'K': return 1e3;
    case 'M': return 1e6;
    case 'G': return 1e9;
    default:
        if (matched) *matched = false;
        return 1.0;
    }
}

} // namespace

bool parseSiText(const QString &text,
                 double storageUnitScale,
                 const QString &baseUnitSymbol,
                 double *outValueInStorageUnits)
{
    if (storageUnitScale <= 0.0 || !std::isfinite(storageUnitScale))
        storageUnitScale = 1.0;

    QString s = text.trimmed();
    if (s.isEmpty()) return false;
    // Normalize Unicode minus sign (U+2212) to ASCII '-'
    s.replace(QChar(0x2212), QLatin1Char('-'));
    // Strip trailing "/div" or "div"
    const int slashIdx = s.indexOf(QLatin1Char('/'));
    if (slashIdx > 0)
        s = s.left(slashIdx).trimmed();

    static const QRegularExpression re(
        QStringLiteral("^([+-]?(?:\\d+\\.?\\d*|\\.\\d+)(?:[eE][+-]?\\d+)?)\\s*([a-zA-Z\\x{00B5}\\x{03BC}\\x{03A9}]*)$"));
    const QRegularExpressionMatch m = re.match(s);
    if (!m.hasMatch()) return false;

    bool numOk = false;
    const double rawNum = m.captured(1).toDouble(&numOk);
    if (!numOk || !std::isfinite(rawNum)) return false;

    const QString unitPart = m.captured(2).trimmed();
    if (unitPart.isEmpty()) {
        // Bare number typed by user: interpret directly in current storage units
        // unless storage scale is 1.0 (already base SI unit).
        if (outValueInStorageUnits) *outValueInStorageUnits = rawNum;
        return true;
    }

    // Check if unitPart equals baseUnitSymbol directly (e.g. "V", "s", "Hz")
    if (!baseUnitSymbol.isEmpty() &&
        unitPart.compare(baseUnitSymbol, Qt::CaseInsensitive) == 0) {
        if (outValueInStorageUnits)
            *outValueInStorageUnits = rawNum / storageUnitScale;
        return true;
    }

    // Special case: "ms" when baseUnitSymbol is "s": 'm' is milli prefix, 's' is base unit
    bool hasPrefix = false;
    const double mult = prefixMultiplier(unitPart.at(0), &hasPrefix);
    if (hasPrefix) {
        const QString rem = unitPart.mid(1).trimmed();
        if (rem.isEmpty() ||
            (!baseUnitSymbol.isEmpty() && rem.compare(baseUnitSymbol, Qt::CaseInsensitive) == 0)) {
            const double physVal = rawNum * mult;
            if (outValueInStorageUnits)
                *outValueInStorageUnits = physVal / storageUnitScale;
            return true;
        }
    }

    return false;
}

QString formatSiAuto(double valueInStorageUnits,
                     double storageUnitScale,
                     const QString &baseUnitSymbol,
                     const QString &trailingSuffix,
                     int significantDigits)
{
    if (!std::isfinite(valueInStorageUnits))
        return QStringLiteral("0 ") + baseUnitSymbol + trailingSuffix;
    if (storageUnitScale <= 0.0 || !std::isfinite(storageUnitScale))
        storageUnitScale = 1.0;

    const double phys = valueInStorageUnits * storageUnitScale;
    const double absV = std::fabs(phys);
    if (absV < 1e-15) {
        return QStringLiteral("0 %1%2").arg(baseUnitSymbol, trailingSuffix).trimmed();
    }

    struct ScaleStep {
        double threshold;
        double scale;
        const char *prefix;
    };
    static const ScaleStep kSteps[] = {
        {1e9,  1e-9, "G"},
        {1e6,  1e-6, "M"},
        {1e3,  1e-3, "k"},
        {1.0,  1.0,  ""},
        {1e-3, 1e3,  "m"},
        {1e-6, 1e6,  "\xC2\xB5"}, // µ in UTF-8
        {1e-9, 1e9,  "n"},
        {0.0,  1e12, "p"}
    };

    const ScaleStep *chosen = &kSteps[3];
    for (const auto &st : kSteps) {
        if (absV >= st.threshold * 0.999999) {
            chosen = &st;
            break;
        }
    }

    const double scaled = phys * chosen->scale;
    const double absScaled = std::fabs(scaled);
    int decimals = 2;
    const int sig = qBound(2, significantDigits, 5);
    if (absScaled >= 100.0) decimals = qMax(0, sig - 3);
    else if (absScaled >= 10.0) decimals = qMax(0, sig - 2);
    else decimals = qMax(0, sig - 1);

    QString numStr = QString::number(scaled, 'f', decimals);
    if (numStr.contains(QLatin1Char('.'))) {
        while (numStr.endsWith(QLatin1Char('0')))
            numStr.chop(1);
        if (numStr.endsWith(QLatin1Char('.')))
            numStr.chop(1);
    }
    return QStringLiteral("%1 %2%3%4")
        .arg(numStr, QString::fromUtf8(chosen->prefix), baseUnitSymbol, trailingSuffix)
        .trimmed();
}

} // namespace SiUnitParser

SiDoubleSpinBox::SiDoubleSpinBox(double storageUnitScale,
                                 const QString &baseUnitSymbol,
                                 const QString &trailingSuffix,
                                 bool decade125Step,
                                 QWidget *parent)
    : QDoubleSpinBox(parent)
    , m_storageScale(storageUnitScale > 0.0 ? storageUnitScale : 1.0)
    , m_baseUnit(baseUnitSymbol)
    , m_trailingSuffix(trailingSuffix)
    , m_decade125(decade125Step)
{
    setDecimals(9);
    setKeyboardTracking(false);
}

void SiDoubleSpinBox::setBaseUnitSymbol(const QString &unitSymbol)
{
    if (m_baseUnit == unitSymbol) return;
    m_baseUnit = unitSymbol;
    setValue(value());
    update();
}

void SiDoubleSpinBox::setTrailingSuffix(const QString &suffix)
{
    if (m_trailingSuffix == suffix) return;
    m_trailingSuffix = suffix;
    setValue(value());
    update();
}

QValidator::State SiDoubleSpinBox::validate(QString &input, int &pos) const
{
    Q_UNUSED(pos);
    const QString t = input.trimmed();
    if (t.isEmpty() || t == QLatin1String("-") || t == QLatin1String("+") ||
        t == QLatin1String(".") || t == QLatin1String("-.") || t == QLatin1String("+.")) {
        return QValidator::Intermediate;
    }

    double parsed = 0.0;
    if (SiUnitParser::parseSiText(t, m_storageScale, m_baseUnit, &parsed)) {
        if (parsed >= minimum() - 1e-12 && parsed <= maximum() + 1e-12)
            return QValidator::Acceptable;
        return QValidator::Intermediate;
    }

    // Allow partial scientific notation or unit typing while editing (e.g. "1.5e", "25u")
    static const QRegularExpression partialRe(
        QStringLiteral("^[+-]?(?:\\d+\\.?\\d*|\\.\\d+)?(?:[eE][+-]?\\d*)?\\s*[a-zA-Z\\x{00B5}\\x{03BC}/]*$"));
    if (partialRe.match(t).hasMatch())
        return QValidator::Intermediate;

    return QValidator::Invalid;
}

double SiDoubleSpinBox::valueFromText(const QString &text) const
{
    double parsed = value();
    if (SiUnitParser::parseSiText(text, m_storageScale, m_baseUnit, &parsed))
        return qBound(minimum(), parsed, maximum());
    return value();
}

QString SiDoubleSpinBox::textFromValue(double val) const
{
    return SiUnitParser::formatSiAuto(val, m_storageScale, m_baseUnit, m_trailingSuffix, 3);
}

void SiDoubleSpinBox::stepBy(int steps)
{
    if (!m_decade125 || steps == 0) {
        QDoubleSpinBox::stepBy(steps);
        return;
    }
    const double direction = steps > 0 ? 1.0 : -1.0;
    double v = qMax(qMax(1e-12, minimum()), value());
    for (int i = 0; i < std::abs(steps); ++i) {
        const double decade = std::pow(10.0, std::floor(std::log10(v)));
        const double limit = v * (1.0 + direction * 1e-7);
        double next = steps > 0 ? maximum() : minimum();
        for (double mult : {0.5, 1.0, 2.0, 5.0, 10.0, 20.0}) {
            const double cand = mult * decade;
            if (steps > 0 && cand > limit) next = qMin(next, cand);
            if (steps < 0 && cand < limit) next = qMax(next, cand);
        }
        v = qBound(minimum(), next, maximum());
    }
    setValue(v);
}
