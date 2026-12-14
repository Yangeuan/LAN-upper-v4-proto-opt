#ifndef SMB_PROTOCOL_ENGINE_H
#define SMB_PROTOCOL_ENGINE_H

#include "bus_protocol_decoders.h"
#include "protocol_decode_store.h"
#include "serial_decoder.h"
#include "smb_record_reader.h"
#include "spi_decoder.h"

#include <QString>
#include <array>
#include <atomic>
#include <functional>
#include <memory>

// ============================================================================
// 百 GB 级全记录高性能协议解码引擎
// 1. .wddec 本地持久化缓存秒开
// 2. .ovw 侧车稀疏空闲段 0 字节剪枝
// 3. Win7 原生 Win32 OVERLAPPED 双缓冲 / 窄通道并发异步流读
// 4. 本地盘多核无损分片并行（滑窗限流，内存严格封顶 < 64~96 MiB）
// 5. SMB 交互式回放 I/O 自动退让
// ============================================================================
namespace SmbProtocolEngine
{

QString computeSerialCacheKey(
    const SmbReplayRecording &record,
    const SerialDecoderConfig &cfg,
    const std::array<SerialDecoder::ChannelScaling, 32> &scaling);

QString computeSpiCacheKey(
    const SmbReplayRecording &record,
    const SpiDecoderConfig &cfg,
    const std::array<SerialDecoder::ChannelScaling, 32> &scaling);

bool tryOpenCachedSerial(
    const SmbReplayRecording &record,
    const SerialDecoderConfig &cfg,
    const std::array<SerialDecoder::ChannelScaling, 32> &scaling,
    double triggerTimeMs,
    SerialDecodeResult &outResult,
    QString *outCacheKey = nullptr);

bool tryOpenCachedSpi(
    const SmbReplayRecording &record,
    const SpiDecoderConfig &cfg,
    const std::array<SerialDecoder::ChannelScaling, 32> &scaling,
    double triggerTimeMs,
    SpiDecodeResult &outResult,
    QString *outCacheKey = nullptr);

SerialDecodeResult decodeSerialRecording(
    const SmbReplayRecording &record,
    const SerialDecoderConfig &cfg,
    const std::array<SerialDecoder::ChannelScaling, 32> &scaling,
    double triggerTimeMs,
    const std::atomic_bool *cancel = nullptr,
    const std::function<void(const SerialDecoder::FullDecodeProgressInfo &info)> &onProgress = nullptr,
    const std::function<void(const std::shared_ptr<const SerialDecodeStore> &store)> &onStoreReady = nullptr,
    bool usePersistentCache = true,
    bool forceReparse = false);

SpiDecodeResult decodeSpiRecording(
    const SmbReplayRecording &record,
    const SpiDecoderConfig &cfg,
    const std::array<SerialDecoder::ChannelScaling, 32> &scaling,
    double triggerTimeMs,
    const std::atomic_bool *cancel = nullptr,
    const std::function<void(const SerialDecoder::FullDecodeProgressInfo &info)> &onProgress = nullptr,
    const std::function<void(const std::shared_ptr<const SpiDecodeStore> &store)> &onStoreReady = nullptr,
    bool usePersistentCache = true,
    bool forceReparse = false);

QString computeGenericBusCacheKey(
    const SmbReplayRecording &record,
    const GenericBusFullConfig &cfg,
    const std::array<SerialDecoder::ChannelScaling, 32> &scaling);

bool tryOpenCachedGenericBus(
    const SmbReplayRecording &record,
    const GenericBusFullConfig &cfg,
    const std::array<SerialDecoder::ChannelScaling, 32> &scaling,
    double triggerTimeMs,
    BusDecodeResult &outResult,
    QString *outCacheKey = nullptr);

BusDecodeResult decodeGenericBusRecording(
    const SmbReplayRecording &record,
    const GenericBusFullConfig &cfg,
    const std::array<SerialDecoder::ChannelScaling, 32> &scaling,
    double triggerTimeMs,
    const std::atomic_bool *cancel = nullptr,
    const std::function<void(const SerialDecoder::FullDecodeProgressInfo &info)> &onProgress = nullptr,
    const std::function<void(const std::shared_ptr<const BusDecodeStore> &store)> &onStoreReady = nullptr,
    bool usePersistentCache = true,
    bool forceReparse = false);

} // namespace SmbProtocolEngine

#endif // SMB_PROTOCOL_ENGINE_H
