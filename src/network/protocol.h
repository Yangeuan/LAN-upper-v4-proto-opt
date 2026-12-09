#ifndef PROTOCOL_H
#define PROTOCOL_H

#include <QtGlobal>
#include <cstddef>

/* ============================================================
 * 一、基础类型简写
 * ============================================================ */
typedef quint8  u8;
typedef quint16 u16;
typedef quint32 u32;
typedef quint64 u64;
typedef qint16  i16;
typedef qint32  i32;
typedef qint64  i64;

/* ============================================================
 * 二、全局常量与宏
 *     【必须与下位机 wd_common.h 完全一致】
 * ============================================================ */
#define WD_MAX_CH               32
#define WD_UDP_PKT_SAMPLES      730
#define WD_FILE_HDR_SIZE        2048
#define WD_FILE_VERSION         2u
#define WD_CH_MASK_WORDS        4

#define WD_MAGIC_CTRL           0x4451
#define WD_MAGIC_UDP            0x57445141
#define WD_MAGIC_FILE           0x57445345

#define WD_PKT_TYPE_RAW         0x60
#define WD_PKT_TYPE_DISPLAY     0x61

#define WD_FLAG_SEG_HEAD        0x01
#define WD_FLAG_SEG_TAIL        0x02

#define WD_UDP_VER              3

// 采样率索引枚举（与下位机一致）
typedef enum {
    WD_SR_1M   = 0,
    WD_SR_500K = 1,
    WD_SR_200K = 2,
    WD_SR_100K = 3,
    WD_SR_50K  = 4,
    WD_SR_20K  = 5,
    WD_SR_10K  = 6,
    WD_SR_MAX
} WdSampleRateIdx;

// 历史文件窗口及旧版环形缓存的默认大小。
#define WD_RING_SAMPLES         1048576u
#define WD_LIVE_RAW_MAX_POINTS  (64u * 1024u * 1024u)
#define WD_LIVE_RAW_BUDGET_BYTES (512u * 1024u * 1024u)

#pragma pack(push, 1)

/* ============================================================
 * 三、TCP 控制协议
 * ============================================================ */
typedef struct {
    u16 magic;
    u8  ver;
    u8  type;
    u8  flags;
    u8  rsvd;
    u16 seq;
    u32 length;
    u32 result;
    u32 hdrCrc;
} WdCtrlHdr;

typedef struct {
    char model[16];
    char fw[16];
    u32  maxCh;
    u32  ddrMB;
} WdCtrlInfoAck;

typedef struct {
    u8  chMask[WD_CH_MASK_WORDS];
    u8  acdc;
    u8  rangeIdx;
    u8  coupling;
    u16 rsvd;
    double probe;
} WdCtrlSetCh;

typedef struct {
    u32 clkIdx;
} WdCtrlSetClk;

typedef struct {
    u32 preSamples;
    u32 postSamples;
} WdCtrlSetLen;

typedef struct {
    u8   enable;
    u8   rsvd[3];
    u32  segSamples;
    char smbPath[256];
} WdCtrlSetSmb;

/* ============================================================
 * 四、UDP 数据协议
 *     ★★ 这份结构必须与下位机 wd_common.h 的 WdUdpHdr 逐字节一致 ★★
 *     之前上位机自造的 UdpPktHdr 字段顺序与下位机不符，导致解析全错，
 *     现在统一直接用 WdUdpHdr，杜绝两端结构漂移。
 * ============================================================ */
typedef struct {
    u32 magic;          // [0-3]   "WDQA"
    u8  ver;            // [4]
    u8  type;           // [5]     RAW / DISPLAY
    u16 flags;          // [6-7]
    u32 capSeq;         // [8-11]  采集段序号
    u32 pktSeq;         // [12-15] 全局包序号（统计丢包）
    u32 sampOffset;     // [16-19] 本包首个样点偏移
    u32 totalSamples;   // [20-23] 本段每通道总样点数
    u64 timeNs;         // [24-31] 段起始 UTC 纳秒
    u32 sampCount;      // [32-35] 本包样点数
    u8  chIndex;        // [36]    通道号 0~31
    u8  sampleRateIdx;  // [37]    ★采样率索引
    u8  rsvd[2];        // [38-39]
    u32 payloadCrc;     // [40-43] payload CRC32

    // ★段级统计（下位机算好，O(1) 直读）
    i64  segRawSum;      // [44-51]
    i32  segRawMin;      // [52-55]
    i32  segRawMax;      // [56-59]
    i32  triggerOffset;  // [60-63]
    u32  segSampleCount; // [64-67]
    u32  statsValid;     // [68-71]
} WdUdpHdr;            // 72 字节

/* ============================================================
 * 五、上位机导出波形文件 .bin
 * ============================================================ */
typedef struct {
    u32 magic;
    u32 version;
    u32 headerSize;
    u32 capSeq;
    u32 chMask;
    u32 sampCount;
    u64 timeNs;
    u32 trigOffset;
    u32 dataCrc;

    double sps[WD_MAX_CH];
    double rangeVpp[WD_MAX_CH];
    double probe[WD_MAX_CH];
    u64 chOffset[WD_MAX_CH];

    i64  sum[WD_MAX_CH];
    i32  chMin[WD_MAX_CH];
    i32  chMax[WD_MAX_CH];

    u8 rsvd[WD_FILE_HDR_SIZE - 40
            - 3 * WD_MAX_CH * 8
            - WD_MAX_CH * 8
            - WD_MAX_CH * 8
            - WD_MAX_CH * 4
            - WD_MAX_CH * 4];
} WdFileHdr;

#pragma pack(pop)

static_assert(sizeof(WdCtrlHdr) == 20,      "WdCtrlHdr must be 20 bytes");
static_assert(sizeof(WdUdpHdr)  == 72,      "WdUdpHdr must be 72 bytes");
static_assert(sizeof(WdFileHdr) == WD_FILE_HDR_SIZE, "WdFileHdr must be 2048 bytes");

/* ============================================================
 * 六、采样率查表：索引 -> Hz
 *     采样率变化时，绘图时间轴只依赖这个值，无需改任何绘制逻辑。
 * ============================================================ */
inline double wdSampleRateHz(u8 idx)
{
    static const double kTable[] = {
        1.0e6, 500.0e3, 200.0e3, 100.0e3, 50.0e3, 20.0e3, 10.0e3, 0.0
    };
    if (idx >= WD_SR_MAX) return 0.0;   // 未知档位按 0 处理，交给上层兜底
    return kTable[idx];
}

/**
 * @brief 计算 CRC32（表驱动实现，与下位机 zlib crc32 结果一致）。
 */
u32 wd_crc32(const void *data, size_t len);

#endif // PROTOCOL_H
