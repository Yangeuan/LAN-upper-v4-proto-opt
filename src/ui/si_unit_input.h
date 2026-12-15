#ifndef SI_UNIT_INPUT_H
#define SI_UNIT_INPUT_H

#include <QDoubleSpinBox>
#include <QString>
#include <QValidator>

// ============================================================================
// Instrument-grade SI physical quantity parser & auto-ranging QDoubleSpinBox.
// Drop-in compatible with QDoubleSpinBox* pointers/signals while allowing direct
// keyboard entry such as "500n", "25u", "2.5m", "1.65V", "115.2k", "12.5M".
// ============================================================================
namespace SiUnitParser {

// Parse a text expression with optional SI prefix (p, n, u/µ, m, k/K, M, G) and unit
// into a numeric value expressed in `storageUnitScale` (e.g. 1e-3 if value is stored in ms,
// 1.0 if stored in V/Hz/s, 1e-6 if stored in µs).
bool parseSiText(const QString &text,
                 double storageUnitScale,
                 const QString &baseUnitSymbol,
                 double *outValueInStorageUnits);

// Format a value (given in `storageUnitScale`) into clean engineering notation,
// e.g. val=0.0005 (storageUnitScale=1e-3, unit="s", suffix="/div") -> "500 ns/div".
QString formatSiAuto(double valueInStorageUnits,
                     double storageUnitScale,
                     const QString &baseUnitSymbol,
                     const QString &trailingSuffix = QString(),
                     int significantDigits = 3);

} // namespace SiUnitParser

class SiDoubleSpinBox : public QDoubleSpinBox
{
    Q_OBJECT
public:
    explicit SiDoubleSpinBox(double storageUnitScale,
                             const QString &baseUnitSymbol,
                             const QString &trailingSuffix = QString(),
                             bool decade125Step = false,
                             QWidget *parent = nullptr);

    void setBaseUnitSymbol(const QString &unitSymbol);
    QString baseUnitSymbol() const { return m_baseUnit; }

    void setTrailingSuffix(const QString &suffix);
    QString trailingSuffix() const { return m_trailingSuffix; }

    void setDecade125Stepping(bool enabled) { m_decade125 = enabled; }
    bool decade125Stepping() const { return m_decade125; }

    QValidator::State validate(QString &input, int &pos) const override;
    double valueFromText(const QString &text) const override;
    QString textFromValue(double val) const override;
    void stepBy(int steps) override;

private:
    double m_storageScale = 1.0;
    QString m_baseUnit;
    QString m_trailingSuffix;
    bool m_decade125 = false;
};

#endif // SI_UNIT_INPUT_H
