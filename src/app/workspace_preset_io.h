#ifndef WORKSPACE_PRESET_IO_H
#define WORKSPACE_PRESET_IO_H

#include "eye_diagram_engine.h"
#include "scope_cursor.h"
#include "scope_dsp.h"
#include "serial_decoder.h"
#include "spi_decoder.h"

#include <QJsonObject>
#include <QString>

struct ChannelData;

namespace WorkspacePresetIo {

void migrateLegacyNetworkSettings();

bool saveJsonToFile(const QString &filePath, const QJsonObject &obj, QString *errOut = nullptr);
bool loadJsonFromFile(const QString &filePath, QJsonObject &outObj, QString *errOut = nullptr);

void saveLayoutToSettings(const QJsonObject &obj);
bool loadLayoutFromSettings(QJsonObject &outObj);
void clearSavedLayout();

QJsonObject serialConfigToJson(const SerialDecoderConfig &cfg, bool panelVisible);
SerialDecoderConfig serialConfigFromJson(const QJsonObject &serObj, bool *outPanelVisible = nullptr);

QJsonObject spiConfigToJson(const SpiDecoderConfig &cfg);
SpiDecoderConfig spiConfigFromJson(const QJsonObject &spiObj);

QJsonObject mathConfigToJson(const MathConfig &mc);
MathConfig mathConfigFromJson(const QJsonObject &mathObj, const MathConfig &fallback);

QJsonObject fftConfigToJson(const FftConfig &fc);
FftConfig fftConfigFromJson(const QJsonObject &fftObj);

QJsonObject eyeDiagramConfigToJson(const EyeDiagramConfig &cfg);
EyeDiagramConfig eyeDiagramConfigFromJson(const QJsonObject &obj);

QJsonObject channelToJson(const ChannelData &cd);
void applyChannelFromJson(const QJsonObject &obj, ChannelData &cd, int chIndex, bool allowRangeUpdate);

QJsonObject cursorStateToJson(const CursorWorkspaceState &state);
CursorWorkspaceState cursorStateFromJson(const QJsonObject &obj);

} // namespace WorkspacePresetIo

#endif // WORKSPACE_PRESET_IO_H
