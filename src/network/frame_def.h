#ifndef FRAME_DEF_H
#define FRAME_DEF_H

/* LAN-upper/frame_def.h is kept as a standalone copy for independent builds. */

#include <stdint.h>

#define FRAME_SOF             0xAAu
#define FRAME_HEADER_LEN      6u
#define FRAME_MAX_LEN         1472u
#define FRAME_UDP_MAX_LEN     1472u
#define FRAME_DEFAULT_PORT    9000u
#define WD6522_CHANNEL_COUNT  32u

/*
 * 每帧由 frame_header_t 和紧随其后的数据区组成。空数据区的 len 为 6。
 * 多字节整数采用小端序。IPv4 地址按点分十进制的顺序填 4 个字节。
 *
 * 下位机默认使用 UDP 9000 和 TCP 9000。UDP/TCP 使用不同传输协议，可绑定相同端口号。
 * 上位机 TCP 控制、应答和实时上传共用一条 TCP 连接。UDP 每个数据报恰好是一帧。
 * 帧长 len 包含帧头，最大为 1472 字节。普通命令收到应答后再发下一条。
 * 应答超时重试时，必须重发相同帧和 seq。搜索设备时，在查询窗口内收集多台设备的应答。
 * 请求的应答原样回显 seq。CMD_DATA_UPLOAD 主动上报时由下位机递增 seq，按 uint16_t 回绕。
 * 同命令应答表示成功并带回数据，其他执行结果使用 CMD_STATUS_RESP。
 */
#define CMD_QUERY_IP          0x50u  // 搜索或查询设备，请求为空，同命令返回 ip_config_t
#define CMD_SET_IP            0x51u  // 请求 ip_config_t，返回 status_resp_t
#define CMD_SET_MODULE_CFG    0x52u  // 请求 module_cfg_t，返回 status_resp_t
#define CMD_START_ACQ         0x53u  // 请求为空或定长强制启动选项，成功返回 record_ref_t
#define CMD_STOP_ACQ          0x54u  // 请求为空，停止采集并收尾后返回 status_resp_t
#define CMD_SAVE_DATA         0x55u  // 请求 save_cfg_t，设置下一轮是否保存，返回 status_resp_t
#define CMD_DELETE_DATA       0x56u  // 请求 record_ref_t，删除指定记录，返回 status_resp_t
#define CMD_QUERY_STORAGE     0x57u  // 请求为空，成功同命令返回 storage_info_t
#define CMD_SOFT_TRIGGER      0x58u  // 请求为空，等待软件触发时有效，返回 status_resp_t
#define CMD_LIST_RECORDS      0x59u  // 请求 record_list_req_t，返回 record_ref_t 数组
#define CMD_LIST_RECORD_FILES 0x5Au  // 请求 record_file_list_req_t，返回 record_file_info_t 数组
#define CMD_DOWNLOAD_FILE     0x5Bu  // 请求 record_file_read_req_t，返回 record_file_chunk_header_t 和文件原始字节
#define CMD_SET_CH_CFG        0x60u  // 请求 ch_cfg_t，一帧配置全部通道，返回 status_resp_t
#define CMD_SET_UPLOAD_MASK   0x61u  // 请求 upload_mask_cfg_t，更新实时反馈通道，返回 status_resp_t
#define CMD_KEEPALIVE         0x62u  // 空请求，采集中每 2 秒发送以续租，返回 status_resp_t
#define CMD_QUERY_DEVICE_INFO 0x63u  // 空请求，返回 device_info_t
#define CMD_QUERY_TRIGGER_OPTIONS 0x64u // 空请求，返回 uint8_t 功能位图
#define CMD_FORCE_TRIGGER     0x65u  // 请求 uint32_t arm_id，返回 status_resp_t
#define CMD_SET_CH_COUPLING   0x66u  // 请求 ch_coupling_cfg_t，返回 status_resp_t
#define CMD_SET_TRIG_EXT      0x67u  // 请求 trig_ext_cfg_t，返回 status_resp_t
#define CMD_SET_SMB_PREVIEW   0x68u  // 请求 smb_preview_cfg_t，配置存储模式实时预览，返回 status_resp_t
#define CMD_SYNC_TIME         0x69u  // 校时探测/下发，请求 time_sync_req_t，应答 time_sync_resp_t
#define CMD_QUERY_TIME_STATUS 0x6Au  // 查询同步状态，空请求，应答 time_status_t
#define CMD_DATA_UPLOAD       0x01u  // 主动上传 upload_header_t 和原始样点
#define CMD_STATUS_RESP       0x02u  // 通用应答，数据区为 status_resp_t
#define CMD_ACQ_COMPLETE      0x20u  // 定长采集正常完成，主动上报 record_ref_t
#define CMD_TRIGGER_ROUND     0x21u  // 模式 3 发布完整轮次后主动上报 trigger_round_t
#define CMD_TRIGGER_EVENT     0x22u  // 通道触发布防及实际触发来源，载荷 trigger_event_t
#define CMD_PREVIEW_DATA      0x23u  // 存储模式实时预览帧，载荷 preview_header_t + 通道优先 int16 样点
#define CMD_RECORD_STATS      0x24u  // 录盘实时状态与硬件 FIFO 溢出遥测，主动上报 record_stats_t

enum {
    FRAME_TRIGGER_SOFTWARE = 0, // 布防后由软件命令触发
    FRAME_TRIGGER_NORMAL   = 1, // 等待指定通道的边沿
    FRAME_TRIGGER_AUTO     = 2, // 通道边沿优先，布防后超时则补采
    FRAME_TRIGGER_AUTO_TIMEOUT_MS = 500,
    FRAME_TRIGGER_OPTION_BOARD_CAPS    = 0x80,
    FRAME_TRIGGER_OPTION_AUTO_FORCE    = 0x01,
    FRAME_TRIGGER_OPTION_FORCE_CAPTURE = 0x02, // 支持强制启动及 arm_id=0
    FRAME_TRIGGER_OPTION_LONG_CAPTURE  = 0x04, // 支持 FRAME_CAPTURE_MAX_UNITS
    FRAME_TRIGGER_OPTION_ACDC_COUPLING = 0x08, // 支持 CMD_SET_CH_COUPLING (0x66)
    FRAME_TRIGGER_OPTION_EXT_TRIGGER   = 0x10, // 支持 CMD_SET_TRIG_EXT (0x67) 与脉宽触发
    FRAME_TRIGGER_OPTION_SMB_PREVIEW   = 0x20, // 支持存储模式 TCP 实时降采样预览 (0x68 / 0x23)
    FRAME_TRIGGER_OPTION_TIME_SYNC     = 0x40, // 支持 CMD_SYNC_TIME (0x69) 与 CMD_QUERY_TIME_STATUS (0x6A)
    FRAME_START_FORCE_CAPTURE = 0x01, // 0x53 的可选字节，本次定长采集强制触发
    FRAME_MODULE_TRIGGER_EVENTS = 0x01 // 0x52 可追加的选项字节，开启通道触发通知
};

enum {
    FRAME_TIME_SOURCE_LOCAL_RTC = 0,
    FRAME_TIME_SOURCE_PC_SYNC   = 1,
    FRAME_TIME_SOURCE_PTP_HW    = 2,
    FRAME_TIME_SOURCE_PPS_HW    = 3
};

enum {
    FRAME_PREVIEW_FLAG_ROUND_START = 0x01,
    FRAME_PREVIEW_FLAG_ROUND_END   = 0x02,
    FRAME_PREVIEW_FLAG_CONTINUOUS  = 0x04
};

enum {
    FRAME_TRIG_EDGE_FALLING   = 1, // 下降沿
    FRAME_TRIG_EDGE_RISING    = 2, // 上升沿
    FRAME_TRIG_EDGE_NEG_PULSE = 4, // 负脉冲触发（对应 WDDAQ2_SetChTrg TrgEdge=4）
    FRAME_TRIG_EDGE_POS_PULSE = 8  // 正脉冲触发（对应 WDDAQ2_SetChTrg TrgEdge=8）
};

#define FRAME_CAPTURE_UNIT_POINTS 1024u
#define FRAME_CAPTURE_MAX_UNITS   16384u
#define FRAME_CAPTURE_MAX_PRETRIGGER_UNITS (FRAME_CAPTURE_MAX_UNITS - 5u)
#define FRAME_CAPTURE_MAX_PRETRIGGER_FOR(max_units) \
    ((uint32_t)(max_units) > 5u ? ((uint32_t)(max_units) - 5u) : 0u)

enum {
    FRAME_TRIGGER_EVENT_ARMED    = 0,
    FRAME_TRIGGER_EVENT_EDGE     = 1,
    FRAME_TRIGGER_EVENT_AUTO     = 2,
    FRAME_TRIGGER_EVENT_FORCED   = 3,
    FRAME_TRIGGER_EVENT_SOFTWARE = 4
};

enum {
    FRAME_STATUS_OK          = 0,
    FRAME_STATUS_BAD_PARAM   = 1,   // 参数或数据区长度错误
    FRAME_STATUS_BAD_STATE   = 2,   // 当前状态不允许执行
    FRAME_STATUS_NO_RECORD   = 3,   // 找不到该保存记录
    FRAME_STATUS_IO_ERROR    = 4,   // 网络配置或存储操作失败
    FRAME_STATUS_UNSUPPORTED = 5    // 未定义的命令或不支持的操作
};

enum {
    FRAME_SAVE_OFF         = 0, // 网络直传
    FRAME_SAVE_CHANNEL_RAW = 1, // 兼容旧版 CHxx.raw
    FRAME_SAVE_SMB_SEGMENT = 2, // SMB 单次定长或连续采集
    FRAME_SAVE_SMB_TRIGGER_RUN = 3 // SMB 重复触发，START 到 STOP 保存为一个记录
};

enum {
    FRAME_CLK_1000KHZ  = 0x0001u, // 1 MHz
    FRAME_CLK_500KHZ   = 0x0002u, // 500 kHz
    FRAME_CLK_250KHZ   = 0x0004u, // 250 kHz
    FRAME_CLK_100KHZ   = 0x0008u, // 100 kHz
    FRAME_CLK_50KHZ    = 0x0010u, // 50 kHz
    FRAME_CLK_25KHZ    = 0x0020u, // 25 kHz
    FRAME_CLK_10KHZ    = 0x0040u, // 10 kHz
    FRAME_CLK_5KHZ     = 0x0080u, // 5 kHz
    FRAME_CLK_EXTERNAL = 0x0400u, // 外部时钟
    FRAME_CLK_PXI      = 0x0800u  // PXI 时钟
};

#define FRAME_CLK_1MHZ FRAME_CLK_1000KHZ

#define CMD_QUERY_BOARD_CAPS   0x6Bu
#define CMD_SET_SAMPLE_RATE_HZ 0x6Cu
#define CMD_SET_CH_FRONTEND    0x6Du
#define CMD_SELECT_BOARD       0x6Eu  // 请求 select_board_req_t，成功返回 board_caps_t
#define CMD_SAVE_DEFAULT_CFG   0x6Fu  // 空请求，持久化当前活动板卡与全套参数为脱机默认，返回 status_resp_t
#define CMD_QUERY_ACTIVE_CFG   0x70u  // 空请求，返回 active_cfg_resp_t（当前生效参数+脱机录盘状态）
#define CMD_QUERY_HOST_TELEMETRY 0x71u // 空请求，返回 host_telemetry_t（温度/CPU/负载/内存/使用时间）
#define CMD_HOST_CONTROL       0x72u  // 请求 host_control_req_t，确认后先返回 status_resp_t 再执行重启服务/整机强制重启
#define FRAME_BOARD_ID_WD6522 0x6522u
#define FRAME_BOARD_ID_WD7104 0x7104u
#define FRAME_CARD_RANGE_6522_10V 0u
#define FRAME_CARD_RANGE_6522_40V 1u
#define FRAME_CARD_RANGE_WD7104 2u
#define FRAME_BOARD_MASK_WD6522 0x0001u
#define FRAME_BOARD_MASK_WD7104 0x0002u
#define FRAME_BOARD_CAP_ACDC_COUPLING 0x00000001u
#define FRAME_BOARD_CAP_GND_COUPLING 0x00000002u
#define FRAME_BOARD_CAP_IMP_50OHM 0x00000004u
#define FRAME_BOARD_CAP_RATE_HZ_CMD 0x00000008u
#define FRAME_BOARD_CAP_PREVIEW_ONLY_HIGH_RATE 0x00000010u
#define FRAME_BOARD_CAP_BOARD_SWITCH   0x00000020u
#define FRAME_BOARD_CAP_PRESET_PERSIST 0x00000040u
#define FRAME_BOARD_CAP_STA_COLL       0x00000080u
#define FRAME_BOARD_CAP_HOST_TELEMETRY 0x00000100u
#define FRAME_BOARD_CAP_HOST_CONTROL   0x00000200u
#define FRAME_HOST_CONTROL_MAGIC           0x52424F54u /* "RBOT" */
#define FRAME_HOST_CONTROL_RESTART_SERVICE 1u          /* 停采落盘后重启下位机采集服务 (~3s) */
#define FRAME_HOST_CONTROL_FORCE_REBOOT    2u          /* 停采落盘并 sync 后强制重启下位机操作系统 (~30s) */
#define FRAME_TELEMETRY_FLAG_SOC_TEMP_VALID   0x0001u
#define FRAME_TELEMETRY_FLAG_MAX_TEMP_VALID   0x0002u
#define FRAME_TELEMETRY_FLAG_NVME_TEMP_VALID  0x0004u
#define FRAME_TELEMETRY_FLAG_CPU_USAGE_VALID  0x0008u
#define FRAME_TELEMETRY_FLAG_LOAD_VALID       0x0010u
#define FRAME_TELEMETRY_FLAG_MEM_VALID        0x0020u
#define FRAME_TELEMETRY_FLAG_UPTIME_VALID     0x0040u
#define FRAME_TELEMETRY_FLAG_TOTAL_TIME_VALID 0x0080u
#define FRAME_TELEMETRY_TEMP_INVALID          ((int16_t)-32768)
#define FRAME_ACTIVE_FLAG_RUNNING      0x01u
#define FRAME_ACTIVE_FLAG_STANDALONE   0x02u
#define FRAME_ACTIVE_FLAG_PRESET_SAVED 0x04u
#define FRAME_ACTIVE_FLAG_STA_COLL_LOW 0x08u
#define FRAME_RANGE_FLAG_ALLOW_50OHM 0x01u
#define FRAME_MAX_BOARD_RATES 20u
#define FRAME_MAX_BOARD_RANGES 12u

#pragma pack(push, 1)
typedef struct {
    uint8_t range_code, flags;
    uint16_t reserved;
    uint32_t nominal_uv, full_scale_uv;
} board_range_desc_t;

typedef struct {
    uint16_t board_id;
    uint8_t card_range, analog_channels;
    uint32_t cap_flags, max_sample_len_k, max_direct_rate_bps;
    uint8_t rate_count, range_count;
    uint16_t available_boards_mask;
    uint32_t rates_hz[FRAME_MAX_BOARD_RATES];
    board_range_desc_t ranges[FRAME_MAX_BOARD_RANGES];
} board_caps_t;

typedef struct { uint32_t sample_rate_hz; } sample_rate_cfg_t;
typedef struct { uint32_t ac_mask, gnd_mask, imp_50ohm_mask; } ch_frontend_cfg_t;
typedef struct { uint16_t board_id; uint16_t reserved; } select_board_req_t;
typedef struct {
    uint16_t board_id;
    uint16_t default_board_id;
    uint8_t  flags;
    uint8_t  acq_mode;
    uint8_t  trg_mode;
    uint8_t  trg_ch;
    uint8_t  trg_edge;
    uint8_t  save_mode;
    uint16_t clk_mask;
    uint32_t sample_rate_hz;
    uint32_t channel_mask;
    uint32_t ac_mask;
    uint32_t gnd_mask;
    uint32_t imp_50ohm_mask;
    uint32_t sample_len_k;
    int32_t  post_trg_k;
    int32_t  trg_level_uv;
    uint16_t pulse_bot_01us;
    uint16_t pulse_top_01us;
    uint32_t holdoff_us;
    uint32_t reserved;
    uint64_t active_record_id;
    uint8_t  range_code[WD6522_CHANNEL_COUNT];
} active_cfg_resp_t;
typedef struct {
    uint32_t flags;
    int16_t  soc_temp_01c;
    int16_t  max_temp_01c;
    int16_t  nvme_temp_01c;
    uint16_t cpu_usage_01pct;
    uint16_t load_1m_x100;
    uint16_t load_5m_x100;
    uint16_t load_15m_x100;
    uint16_t cpu_cores;
    uint32_t mem_total_mib;
    uint32_t mem_used_mib;
    uint32_t reserved0;
    uint64_t boot_uptime_s;
    uint64_t service_uptime_s;
    uint64_t total_usage_s;
    uint64_t boot_count;
} host_telemetry_t;
typedef struct {
    uint32_t magic;    /* 必须为 FRAME_HOST_CONTROL_MAGIC */
    uint8_t  action;   /* FRAME_HOST_CONTROL_RESTART_SERVICE 或 FRAME_HOST_CONTROL_FORCE_REBOOT */
    uint8_t  flags;    /* 预留，填 0 */
    uint16_t reserved; /* 预留，填 0 */
} host_control_req_t;
#ifdef __cplusplus
#define FRAME_ASSERT_SIZE(type, size) static_assert(sizeof(type) == size, #type)
#else
#define FRAME_ASSERT_SIZE(type, size) _Static_assert(sizeof(type) == size, #type)
#endif
FRAME_ASSERT_SIZE(board_range_desc_t, 12);
FRAME_ASSERT_SIZE(board_caps_t, 244);
FRAME_ASSERT_SIZE(sample_rate_cfg_t, 4);
FRAME_ASSERT_SIZE(ch_frontend_cfg_t, 12);
FRAME_ASSERT_SIZE(select_board_req_t, 4);
FRAME_ASSERT_SIZE(active_cfg_resp_t, 96);
FRAME_ASSERT_SIZE(host_telemetry_t, 64);
FRAME_ASSERT_SIZE(host_control_req_t, 8);
#undef FRAME_ASSERT_SIZE

typedef struct {
    uint8_t  sof;                   // 固定 FRAME_SOF
    uint8_t  cmd;                   // 命令字
    uint16_t len;                   // 整帧字节数，含帧头
    uint16_t seq;                   // 请求序号；应答回显。主动上报帧由下位机递增
} frame_header_t;

/*
 * CMD_QUERY_IP 的成功应答和 CMD_SET_IP 的请求共用这 18 字节。
 * 查询时设备返回本机 MAC 及当前网络配置。上位机按 MAC 区分搜索结果。
 * 设置时 mac 填目标网卡的 MAC，仅匹配的设备应答并处理。
 * 例如 192.168.0.81 填 C0 A8 00 51。无网关填 00 00 00 00。
 * 空闲时受理设置 IP。成功应答表示配置已受理，应答后应用新配置。
 */
typedef struct {
    uint8_t mac[6];                 // 查询时为本机 MAC，设置时为目标 MAC
    uint8_t ip[4];
    uint8_t netmask[4];
    uint8_t gateway[4];
} ip_config_t;

/* CMD_QUERY_DEVICE_INFO 成功应答，range_mask/clock_mask 为小端硬件掩码。 */
typedef struct {
    uint8_t  card_range;            // 0=±10 V 板卡，1=±40 V 板卡
    uint8_t  analog_channels;      // 模拟输入通道数
    uint16_t range_mask;            // WDDAQ2_RANGE_* 位掩码
    uint16_t clock_mask;            // DAQ2_CLK_* 位掩码
} device_info_t;

/*
 * 板卡和通道参数在空闲时设置。连续模式立即采集，定长模式按 trg_mode 等待触发。
 * acq_mode 选择定长或连续采集，trg_mode 独立选择触发方式。
 * sample_len_k 和 post_trg_k 仅对定长模式有效。连续模式下位机通过 FIFO 读取新增数据。
 * 实时反馈通道由 CMD_SET_UPLOAD_MASK 单独设置，可在采集中修改。
 */
typedef struct {
    uint8_t  acq_mode;              // 0 定长采集，1 连续采集
    uint8_t  trg_mode;              // FRAME_TRIGGER_*。单次等真实边沿时使用 NORMAL
    uint8_t  trg_ch;                // 通道触发源 CH0..CH31，须小于板卡通道数且已启用
    uint8_t  trg_edge;              // 通道触发有效：1/2 边沿，或 4/8 正负脉宽（需 EXT_TRIGGER）
    uint16_t clk_mask;              // 取一个 FRAME_CLK_* 值
    uint16_t upload_pts;            // 每次反馈每通道的点数
    uint32_t sample_len_k;          // 单次采样长度，单位 1024 点
    int32_t  post_trg_k;            // 单次采样延时，单位 1024 点
    int32_t  trg_level_uv;          // trg_ch 的触发电平，单位 µV
} module_cfg_t;

/* CMD_SET_CH_COUPLING 载荷：每路耦合方式（需具备 FRAME_TRIGGER_OPTION_ACDC_COUPLING 能力）。 */
typedef struct {
    uint32_t ac_mask;               // bit n=1 为交流耦合(AC)，0 为直流耦合(DC)
} ch_coupling_cfg_t;

/* CMD_SET_TRIG_EXT 载荷：脉宽上限/下限与触发释抑（需具备 FRAME_TRIGGER_OPTION_EXT_TRIGGER 能力）。 */
typedef struct {
    uint16_t pulse_bot_01us;        // 脉宽下限，1..65535，单位 0.1 µs
    uint16_t pulse_top_01us;        // 脉宽上限，1..65535，单位 0.1 µs
    uint32_t holdoff_us;            // 触发释抑时间，单位 µs
} trig_ext_cfg_t;

/* 0x65 非零 arm_id 指定已就绪的一轮，过期或已触发返回 BAD_STATE。
 * 支持 FORCE_CAPTURE 时，arm_id=0 可在预采期间提交。
 * 若本轮已触发，设备存储的多轮会话在下一轮执行，独立定长采集返回 BAD_STATE。
 * 0x65 成功表示受理，实际触发来源由 0x22 和存储记录报告。
 * 0x52 可在 module_cfg_t 后追加 uint8_t 选项。置位 FRAME_MODULE_TRIGGER_EVENTS
 * （或选择 AUTO）启用 0x22：布防就绪和触发后通知，已触发通知在波形前发出。
 * SMB 的每轮目录以 trigger.event 保存单字节实际触发来源（未提供时按旧记录处理）。
 */
typedef struct {
    uint32_t arm_id;                // 本次布防编号，非零，服务进程内递增
    uint8_t  event;                 // FRAME_TRIGGER_EVENT_*
} trigger_event_t;

/* 协议量程编号按电压定义。下位机映射为板卡支持的 WDDAQ2 量程掩码。 */
enum {
    FRAME_RANGE_0_3125V = 1, // 0.3125 V
    FRAME_RANGE_0_625V  = 2, // 0.625 V
    FRAME_RANGE_1_25V   = 3, // 1.25 V
    FRAME_RANGE_2_5V    = 4, // 2.5 V
    FRAME_RANGE_5V      = 5, // 5 V
    FRAME_RANGE_10V     = 6, // 10 V
    FRAME_RANGE_20V     = 7, // 20 V
    FRAME_RANGE_40V     = 8, // 40 V
    FRAME_RANGE_0_1V = 9, FRAME_RANGE_0_2V = 10,
    FRAME_RANGE_0_5V = 11, FRAME_RANGE_1V = 12
};

/* CMD_SET_CH_CFG 载荷固定 36 字节。字节 0..3 为小端使能位图，bit n 对应 CHn；字节 4+n 为 CHn 量程编号。 */
typedef struct {
    uint32_t enable_mask;           // 小端位图，bit n=1 启用 CHn
    uint8_t  range_code[WD6522_CHANNEL_COUNT]; // 下标 n 设置 CHn，取值为 FRAME_RANGE_*
} ch_cfg_t;

/* CMD_SET_UPLOAD_MASK 载荷。采集中可更新，下一上传帧起生效。 */
typedef struct {
    uint32_t upload_ch_mask;        // 小端位图，须为 enable_mask 的子集；0 关闭实时反馈
} upload_mask_cfg_t;

/*
 * CMD_DATA_UPLOAD 发给启动采集的 TCP 或 UDP 对端。每个 UDP 数据报恰好一帧。
 * 数据区先放 upload_header_t，再放 uint16_t 原始 ADC 码。
 * 按通道号升序排列，每路连续存放 pt_count 点。样点区字节数为通道数 × pt_count × 2。
 * 同一个采样窗口按通道拆帧时，first_point、total_points 和 pt_count 一致。
 * 整帧超过 FRAME_UDP_MAX_LEN 时按点数拆分，头部填写本帧实际范围。
 */
typedef struct {
    uint32_t ch_mask;               // 本帧包含的通道，bit n 对应 CHn
    uint64_t first_point;           // 每通道首点在本轮采集中的下标，从 0 开始
    uint64_t total_points;          // 取数时本轮每通道已采的总点数
    uint16_t pt_count;              // 本帧每通道点数
} upload_header_t;

/* CMD_SET_SMB_PREVIEW 载荷（需具备 FRAME_TRIGGER_OPTION_SMB_PREVIEW 能力）。 */
typedef struct {
    uint32_t preview_ch_mask;       // 实时预览通道掩码（须为 enable_mask 子集；0 关闭）
    uint16_t interval_ms;           // 预览刷新间隔 ms（0 使用默认 50，范围 10..2000）
    uint16_t max_points;            // 定长单轮每通道最大预览点数（0 使用默认 8192，范围 512..16384）
} smb_preview_cfg_t;

/* CMD_PREVIEW_DATA 载荷头，后接按通道优先排列的 uint16_t 降采样预览样点。 */
typedef struct {
    uint32_t ch_mask;               // 本帧包含的预览通道位图
    uint64_t first_point;           // 预览时间轴首点下标（连续/定长均从 0 连续递增）
    uint64_t total_points;          // 原始全速每通道总点数（用于进度与定长总长）
    uint16_t decim;                 // 降采样倍率（>=1；预览有效采样率 = sample_rate / decim）
    uint16_t pt_count;              // 本帧每通道预览点数
    uint8_t  flags;                 // FRAME_PREVIEW_FLAG_*
    uint8_t  trigger_event;         // 定长模式本轮触发事件（FRAME_TRIGGER_EVENT_*）
} preview_header_t;

/*
 * 通用应答带回原命令字。查询或启动失败时也用这条应答，
 * 成功时需要返回数据的命令使用各自的数据区。
 */
typedef struct {
    uint8_t  request_cmd;           // 上位机发来的命令字
    int32_t  status;                // 0 成功，正值为 FRAME_STATUS_*，负值为 WDDAQ2 API 原错误码
} status_resp_t;

/*
 * 空闲时配置下一次启动。成功启动后消耗此设置。
 * SMB 模式保存全部启用通道，上传掩码须为 0。
 * 模式 3 仅用于定长采集。下位机每轮结束后重新布防，软件触发自动执行。
 * 每次 START 只分配一个记录号。STOP 收尾后返回，保留全部已完成轮次。
 */
typedef struct {
    uint8_t enable;                 // 取 FRAME_SAVE_* 值
} save_cfg_t;

/*
 * CMD_START_ACQ 成功时带回本轮记录号，0 表示本轮未启用保存。
 * 启用保存时，下位机分配唯一、递增的非零编号，顶层目录名用编号的十进制文本。
 * 模式 1 保存 CHxx.raw。模式 2 保存 record.json、seg-NNNNNNNN.bin 与 record.end。
 * 模式 3 在 record.json 中设置 trigger_run=true。round-NNNNNNNN 从 1 编号，
 * 每个子目录保存该轮的分段及 record.end，段号和点号从 0 重新计算。
 * 顶层 rounds.done 为小端 uint32_t 已提交轮数，完成一轮后更新。
 * 停止应答在保存文件关闭后返回。CMD_DELETE_DATA 传入已结束记录的编号，0 非法。
 */
typedef struct {
    uint64_t record_id;
} record_ref_t;

typedef struct {
    uint64_t record_id;
    uint32_t round;                 // 已发布的轮次编号，从 1 开始
} trigger_round_t;

/* CMD_RECORD_STATS (0x24)：录盘期间约每秒主动上报一次，发生硬件 FIFO 溢出时立即推送。 */
enum {
    FRAME_REC_STAT_FLAG_DIRECT_IO     = 0x01u, // 当前段已启用 O_DIRECT
    FRAME_REC_STAT_FLAG_OVW_ACTIVE    = 0x02u, // 当前段正在生成 .ovw 缩略图
    FRAME_REC_STAT_FLAG_FIFO_HIGH     = 0x04u, // 板载硬件缓存水位曾 >= 75%
    FRAME_REC_STAT_FLAG_FIFO_OVERFLOW = 0x08u, // 发生过硬件缓存溢出/回绕丢点
    FRAME_REC_STAT_FLAG_RING_STALL    = 0x10u  // 异步写盘环曾发生背压等待
};

typedef struct {
    uint64_t record_id;             // 当前记录号
    uint64_t written_points;        // 已落盘每通道样点数
    uint64_t written_bytes;         // 已落盘有效字节数
    uint32_t write_kbps;            // 最近窗口平均写盘速率 (KB/s, 1000 B/s)
    uint32_t elapsed_ms;            // 已录时长 (ms)
    uint32_t fifo_hwm_permille;     // 板载硬件缓存峰值水位 (0..1000 ‰)
    uint32_t fifo_overflows;        // 累计硬件缓存溢出/回绕次数
    uint32_t ring_stalls;           // 累计异步写盘环背压停顿次数
    uint32_t flags;                 // FRAME_REC_STAT_FLAG_*
} record_stats_t;                   // 48 bytes

/* SMB 文件头之后重复 uint32_t 块点数与该块的通道优先 uint16_t 原始样点。 */
#define FRAME_SMB_METADATA_VERSION 1u  // record.json 的版本
#define FRAME_SEGMENT_MAGIC "WD22"
#define FRAME_SEGMENT_VERSION 1u
#define FRAME_SEGMENT_MAX_BYTES (32u * 1024u * 1024u)

typedef struct {
    uint8_t  magic[4];              // ASCII WD22
    uint16_t version;               // 1
    uint16_t header_len;            // 40
    uint64_t record_id;
    uint32_t segment_index;         // 0 起始
    uint32_t channel_mask;          // bit n 对应 CHn
    uint64_t first_point;           // 本段首点，每通道计
    uint32_t sample_rate_hz;
    uint32_t point_count;           // 本段每通道点数，等于各块点数之和
} smb_segment_header_t;

/* SMB record.end 文件。模式 3 顶层 segment_count 表示已完成轮数，
 * total_points 为这些轮次的每通道点数之和。轮次内的字段按分段统计。 */
typedef struct {
    uint64_t record_id;
    int32_t  status;                // FRAME_STATUS_OK / BAD_STATE / IO_ERROR
    uint32_t segment_count;
    uint64_t total_points;          // 每通道点数
} smb_record_end_t;

/*
 * 文件下载只针对已停止并关闭文件的记录。
 * 列表响应为结构体连续数组，条目数由帧长计算。记录和文件均按编号递增分页，无更多条目时返回空数据区。
 */
typedef struct {
    uint64_t after_record_id;       // 0 从最早记录开始，否则返回更大的记录号
    uint16_t max_count;             // 本次最多返回的记录数，须大于 0
} record_list_req_t;

typedef struct {
    uint64_t record_id;
    uint32_t after_file_id;         // 0 从第一个文件开始，否则返回更大的文件号
    uint16_t max_count;             // 本次最多返回的文件数，须大于 0
} record_file_list_req_t;

typedef struct {
    uint32_t file_id;               // 按记录内路径排序，从 1 编号，记录关闭后固定
    uint8_t  channel;               // 0..31
    uint64_t file_size;             // 文件字节数
} record_file_info_t;

typedef struct {
    uint64_t record_id;
    uint32_t file_id;
    uint64_t offset;                // 文件字节偏移，从 0 开始
    uint16_t max_bytes;             // 请求读取 1..FRAME_FILE_CHUNK_MAX 字节；offset 必须小于文件长度
} record_file_read_req_t;

/* CMD_DOWNLOAD_FILE 响应载荷以此结构开头，后接 data_len 个原文件字节，offset 与请求一致。 */
typedef struct {
    uint64_t record_id;
    uint32_t file_id;
    uint64_t file_size;
    uint64_t offset;
    uint16_t data_len;
} record_file_chunk_header_t;

#define FRAME_FILE_CHUNK_MAX (FRAME_UDP_MAX_LEN - FRAME_HEADER_LEN - sizeof(record_file_chunk_header_t))

/*
 * CMD_QUERY_STORAGE 成功应答，容量按实际保存卷统计。
 * 无有效采样率或未启用任何通道时，remain_seconds 填 0。
 */
typedef struct {
    uint64_t total_bytes;           // 存储总容量
    uint64_t free_bytes;            // 可用字节数
    uint64_t remain_seconds;        // (free_bytes 扣除保留空间) / (每通道采样率 × 启用通道数 × 2)
} storage_info_t;

/* CMD_SYNC_TIME (0x69) 请求与应答，及 CMD_QUERY_TIME_STATUS (0x6A) 应答。 */
typedef struct {
    int64_t  client_send_epoch_ns;  // 客户端发送时刻 (UTC ns)
    uint8_t  apply_offset;          // 0=仅做RTT往返探测; 1=下发校准偏移(非PTP锁定时生效)
    uint8_t  reserved[3];
    int64_t  apply_offset_ns;       // server_true_ns - server_raw_ns（当 apply_offset=1 有效）
    uint32_t est_rtt_ns;            // 客户端测得最小往返 RTT (ns)
} time_sync_req_t;                  // 24 bytes

typedef struct {
    int64_t  client_send_epoch_ns;  // 原样回显
    int64_t  server_recv_epoch_ns;  // 服务端收到请求时刻 (UTC ns)
    int64_t  server_send_epoch_ns;  // 服务端发出应答时刻 (UTC ns)
    uint8_t  time_source;           // FRAME_TIME_SOURCE_*
    uint8_t  ptp_locked;            // 1=PTP硬件锁定, 0=未锁定
    int16_t  tai_minus_utc_s;       // 37
    uint32_t sync_uncertainty_ns;   // 估算不确定度 (ns)
} time_sync_resp_t;                 // 32 bytes

typedef struct {
    int64_t  server_epoch_ns;       // 当前服务端校准后时刻 (UTC ns)
    int64_t  ptp_offset_ns;         // PTP偏移或软件偏移 (ns)
    uint32_t sync_uncertainty_ns;   // 估算不确定度 (ns)
    uint8_t  time_source;           // FRAME_TIME_SOURCE_*
    uint8_t  ptp_locked;            // 1=锁定, 0=未锁定
    int16_t  tai_minus_utc_s;       // 37
} time_status_t;                    // 24 bytes

/* 存储格式 v2：64 字节自然对齐分段头。 */
#define FRAME_SMB_METADATA_VERSION_V2 2u
#define FRAME_SEGMENT_VERSION_V2      2u
#define FRAME_SEGMENT_HEADER_V2_BYTES 64u
#define FRAME_SEGMENT_FLAG_TIME_SRC_MASK  0x0000000Fu
#define FRAME_SEGMENT_FLAG_TIME_VALID     0x00000010u
#define FRAME_SEGMENT_FLAG_TIME_SCALE_TAI 0x00000020u

typedef struct {
    uint8_t  magic[4];              /* 0..3   "WD22" */
    uint16_t version;               /* 4..5   2 */
    uint16_t header_len;            /* 6..7   64 */
    uint32_t flags;                 /* 8..11  bit0..3=time_source, bit4=time_valid, bit5=TAI */
    uint32_t segment_index;         /* 12..15 0-based */
    uint64_t record_id;             /* 16..23 */
    uint32_t channel_mask;          /* 24..27 */
    uint32_t sample_rate_hz;        /* 28..31 */
    uint64_t first_point;           /* 32..39 */
    uint32_t point_count;           /* 40..43 */
    uint32_t sync_uncertainty_ns;   /* 44..47 */
    int64_t  first_point_epoch_ns;  /* 48..55 (TAI epoch ns when TAI flag set, else UTC) */
    int64_t  last_point_epoch_ns;   /* 56..63 */
} smb_segment_header_v2_t;

#pragma pack(pop)

#endif
