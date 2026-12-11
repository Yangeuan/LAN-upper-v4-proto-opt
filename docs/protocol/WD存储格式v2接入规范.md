# WD 存储格式 v2 接入规范

> 适用设备：WD6522（及后续三期 WD7104 兼容）下位机 `wd6522d` 落盘的开放自描述记录目录。  
> 设计目标：零依赖、高速裸写、纳秒级 TAI/UTC 精确时标、多机 IEEE 1588 对齐，第三方软件（Python / MATLAB / C++ / LabVIEW）可直接读取。

---

## 1. 目录结构

每条采集记录对应一个以十进制 `record_id` 命名的目录：

```text
<record_id>/
├── record.json              # 全自描述元数据（schema_version = 2）
├── time_anchors.csv         # 时间锚点表（用于分段线性插值消除晶振漂移）
├── seg-00000000.bin         # 模式 2：原始数据分段（64B v2 头 + 数据块）
├── seg-00000000.ovw         # 可选：44B 头 + 256 点/桶 min/max 缩略图
├── trigger.event            # 可选：单字节实际触发源（1=边沿,2=自动,3=强制,4=软触发）
├── record.end               # 24B 小端结束标记（record_id, status, segment/round_count, total_points）
└── [仅模式 3 重复触发]
    ├── rounds.done          # 4B 小端 uint32：已提交完整轮数
    └── round-00000001/
        ├── round.json       # 该轮触发时刻与元信息
        ├── seg-00000000.bin # 该轮分段（段号与点号从 0 起）
        ├── seg-00000000.ovw
        ├── trigger.event
        └── record.end
```

---

## 2. `seg-NNNNNNNN.bin` 二进制格式（小端序）

### 2.1 64 字节定长 v2 分段头（`smb_segment_header_v2_t`）

| 字节偏移 | 长度 | 类型 | 字段名 | 说明 |
| --- | --- | --- | --- | --- |
| `0..3` | 4 | `char[4]` | `magic` | 固定 ASCII `"WD22"` |
| `4..5` | 2 | `uint16` | `version` | `2` |
| `6..7` | 2 | `uint16` | `header_len` | `64` |
| `8..11` | 4 | `uint32` | `flags` | `bit0..3`=时间源（`0=local_rtc, 1=pc_sync, 2=ptp_hw, 3=pps_hw`）；`bit4=0x10` 时标有效；`bit5=0x20` TAI 尺度 |
| `12..15` | 4 | `uint32` | `segment_index` | 0-based 分段序号 |
| `16..23` | 8 | `uint64` | `record_id` | 记录编号 |
| `24..27` | 4 | `uint32` | `channel_mask` | 启用通道位图（`bit n` 对应 `CHn`） |
| `28..31` | 4 | `uint32` | `sample_rate_hz` | 标称采样率（Hz） |
| `32..39` | 8 | `uint64` | `first_point` | 本段首点序号（每通道计） |
| `40..43` | 4 | `uint32` | `point_count` | 本段每通道总点数（等于后续各块点数之和） |
| `44..47` | 4 | `uint32` | `sync_uncertainty_ns` | 估算时间不确定度（ns） |
| `48..55` | 8 | `int64` | `first_point_epoch_ns` | 本段首点绝对时刻（置位 `bit5` 时为 TAI ns） |
| `56..63` | 8 | `int64` | `last_point_epoch_ns` | 本段末点绝对时刻（置位 `bit5` 时为 TAI ns） |

### 2.2 数据块体（紧随 64B 头之后重复至文件末尾）

```text
Repeat until EOF:
  uint32_t block_points                    # 本块每通道点数 N
  int16_t  ch0_samples[N]                  # 第 1 个启用通道的 N 个有符号 16 位原始 ADC 码
  int16_t  ch1_samples[N]                  # 第 2 个启用通道的 N 个有符号 16 位原始 ADC 码
  ...                                      # 按 channel_mask 中置位通道号升序排列
```

---

## 3. `record.json`（`schema_version: 2`）

```json
{
  "schema_version": 2,
  "version": 2,
  "record_id": "1",
  "device": {
    "device_id": "wd-node-01",
    "mac": "7A:52:6A:F4:B0:61",
    "hostname": "topeet",
    "board_model": "WD6522"
  },
  "acquisition": {
    "acq_mode": 1,
    "trigger_run": false,
    "sample_rate_hz": 100000,
    "actual_sample_rate_hz": 100000.24,
    "channel_mask": 3,
    "card_range": 0,
    "configured_points_per_channel": null
  },
  "time": {
    "time_scale": "TAI",
    "tai_minus_utc_s": 37,
    "start_epoch_ns": 1796050837123456789,
    "start_iso": "2026-11-30T15:00:00.123456789Z",
    "time_source": "ptp_hw",
    "sync_uncertainty_ns": 50000
  },
  "channels": [
    {
      "ch": 0,
      "name": "CH0",
      "range_code": 6,
      "range_v": 10,
      "scale_v_per_lsb": 0.0003662109375,
      "offset_v": 0.0,
      "coupling": "DC",
      "impedance_ohm": 1000000
    }
  ],
  "trigger": null
}
```

- 定长模式（`acq_mode: 0`）下 `trigger` 对象包含：`mode`、`channel`、`edge`（`"falling"` / `"rising"` / `"neg_pulse"` / `"pos_pulse"`）、`edge_code`、`level_v`、`level_uv`、`point`、`trigger_epoch_ns`、`trigger_iso`。
- 记录关闭收尾时若锚点数量 $\ge 2$ 且时间跨度 $\ge 0.1\text{ s}$，下位机会原子回写拟合后的 `actual_sample_rate_hz`。

## 4. `round.json`（模式 3 重复触发每轮目录内）

```json
{
  "round": 1,
  "trigger_epoch_ns": 1796050837228314789,
  "trigger_iso": "2026-11-30T15:00:00.228314789Z",
  "trigger_point": 1024,
  "trigger_event": 2,
  "points_per_channel": 4096,
  "time_source": "ptp_hw",
  "sync_uncertainty_ns": 50000
}
```

---

## 5. 物理电压换算

第三方软件无需了解 6522/7104 硬件满量程表，直接使用 `record.json` 中对应通道的系数：

$$V = \text{raw\_i16} \times \text{scale\_v\_per\_lsb} + \text{offset\_v}$$

其中 `raw_i16` 为有符号 16 位小端整数（`-32768 .. 32767`）。

---

## 6. `time_anchors.csv` 与分段线性插值纠漂

`time_anchors.csv` 首行为表头，每段发布及起止时追加锚点：

```csv
sample_index,epoch_ns,mono_ns,uncertainty_ns,source
0,1796050837123456789,4123456789012,50000,ptp_hw
100000,1796050838123454321,4124456786544,50000,ptp_hw
```

对任意样点序号 $n$，定位相邻锚点 $(s_k, t_k)$ 与 $(s_{k+1}, t_{k+1})$（满足 $s_k \le n \le s_{k+1}$，超出范围则按最近区间外推或按 `actual_sample_rate_hz` 推算），其绝对时刻（TAI ns）为：

$$t(n) = t_k + \operatorname{round}\!\left((n - s_k) \cdot \frac{t_{k+1} - t_k}{s_{k+1} - s_k}\right)$$

---

## 7. TAI 与 UTC 换算及防双精度截断

- 所有 `*_epoch_ns` 统一写入 **TAI 纳秒**（`tai_minus_utc_s = 37`），所有 `*_iso` 字符串明确按 **UTC** 输出为 `YYYY-MM-DDTHH:MM:SS.nnnnnnnnnZ`：
  $$\text{utc\_epoch\_ns} = \text{tai\_epoch\_ns} - \text{tai\_minus\_utc\_s} \times 10^9$$
- MATLAB / JavaScript 等默认以 53-bit IEEE 754 `double` 解析 JSON 数值的环境，请优先解析 `*_iso` 或以 64 位整数读取二进制头中的 `first_point_epoch_ns`，避免低位纳秒精度丢失。
- 参考解析脚本见 [`tools/read_wd_v2.py`](../tools/read_wd_v2.py)（仅依赖 Python 3 标准库）。
