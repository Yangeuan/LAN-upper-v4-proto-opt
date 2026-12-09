#include "protocol.h"

namespace {

quint32 g_crcTable[256];
bool g_crcTableReady = false;

/**
 * @brief 初始化 CRC32 查表。
 */
void initCrcTable()
{
    if (g_crcTableReady) {
        return;
    }

    for (quint32 i = 0; i < 256; ++i) {
        quint32 c = i;
        for (int j = 0; j < 8; ++j) {
            if (c & 1u) {
                c = 0xEDB88320u ^ (c >> 1);
            } else {
                c >>= 1;
            }
        }
        g_crcTable[i] = c;
    }

    g_crcTableReady = true;
}

} // namespace

/**
 * @brief 计算 CRC32。
 * @param data 数据指针。
 * @param len 数据长度。
 * @return CRC32 值。
 */
u32 wd_crc32(const void *data, size_t len)
{
    initCrcTable();

    const quint8 *p = static_cast<const quint8 *>(data);
    quint32 crc = 0xFFFFFFFFu;

    for (size_t i = 0; i < len; ++i) {
        crc = g_crcTable[(crc ^ p[i]) & 0xFFu] ^ (crc >> 8);
    }

    return crc ^ 0xFFFFFFFFu;
}