# WD6522 数字示波器上位机 V4 (`LAN-upper-v4`)

基于 **Qt 5.14.2 (MinGW 64-bit / C++14)** 与单端口 TCP/SMB 混合协议实现的 32 通道（0 起始编号 `CH0..CH31`）模块化多窗口示波器工作台，完整兼容 V2 与 V3 下位机固件。

---

## 一、V4 核心架构

### 1. 「功能」菜单与 8 个可停靠或浮动的面板
- 顶部「功能」菜单提供面板勾选开关（`Ctrl+1..8`）。停靠窗口支持位置锁定、独立浮窗、拖放及标签页合并，程序会保存和恢复窗口布局。
  - **常规**（默认打开，顶置）：[scope_quick_bar.cpp](./scope_quick_bar.cpp) 高频直接旋钮条（支持悬停滚轮 `1-2-5` / `Shift` 粗调 / `Ctrl` 微调），集成了主控、焦点通道垂直档位和位移、水平时基与**左右偏移 (H-Pos)**、触发摘要胶囊浮层 + 触发电平、光标快捷条。
  - **通道管理**（默认打开，左侧）：32 通道列表与单通道检视卡；切换到「数据回放」时就地切换为回放文件/设备记录浏览，工作区不跳动。
  - **测量表**（默认打开，底部）：14 项波形指标、Welford 统计与双通道延迟/相位测量。
  - **采集·显示**（默认关闭，按需打开，右侧）：完整触发配置、采集处理（`普通采样 / 峰值 / 平均 / 高分 / 包络`）、绘制方式、余晖及 XY 李萨如。
  - **运算**（右侧）：数学通道 M1 和参考波形。
  - **FFT 频谱**（底部）：通道、窗函数、幅度刻度和 FFT 点数（自动或 1,024 至 65,536 点）。可输入起止频率，也可用滚轮缩放频率轴，双击恢复全频段。固定点数需要对应数量的连续样点。
  - **电源品质分析**：打开 FFT，并在「电源测量」页显示同一通道的总有效值、直流平均值、交流有效值、峰峰值、频率估计和峰值因数。侧栏的「频谱设置」可切换通道与 FFT 参数。
  - **光标**（右侧）：多组光标与波形跟踪。
  - **协议解码**（默认关闭，按需打开，底部）：[protocol_dock_widget.cpp](./protocol_dock_widget.cpp) 独立串行解码工作区（`UART / RS-232 / RS-485 / RS-422`、单通道硬件差分 / 双通道 `A−B`、自动阈值/波特率、可折叠配置栏 + 虚拟化协议表并排视图）。
- 「功能」统一管理测量表、运算、FFT、光标与协议解码。面板开关同步启停功能，多个面板可同时打开。
- 「功能」的协议解码子菜单提供串口、429、1553、SPI、CAN、I²C。串口沿用现有解码器，其余五项提供预留页。
- 「功能 → 工作区布局」可切换默认示波布局和专注全屏波形（F11）。

### 2. 中央画布与串行解码增强（`waveformwidget`, `serial_decoder`, `protocol_decode_controller`）
- 每个时域绘图区共用时间轴与网格。叠加时按通道显示零位、垂直档位与带符号的位移电压，单条波形或共轴时显示纵向数字刻度。底部通道徽章支持单击切换焦点与双击打开设置，悬停「+N」可查看其余通道。
- `SerialDecoder::estimateBaudRate()` 针对低占空 `1T` 载荷、低过采样量化（`< 4x/位`）及长空闲单字节报文做了抗干扰边界加固。
- 完整变更历程见 [CHANGES.md](./CHANGES.md)。

---

## 二、构建与运行（64-bit Windows · Qt 5.14.2 `mingw73_64`）

```powershell
cmd /c mklink /J C:\tmp\v4_src_junc "D:\work\record\杨烨源2026年工作档案\WDPCIE\caiji\LAN-upper-v4"
$env:PATH = "C:\Qt\Qt5.14.2\5.14.2\mingw73_64\bin;C:\Qt\Qt5.14.2\Tools\mingw730_64\bin;" + $env:PATH
mkdir C:\tmp\v4_build -Force | Out-Null
cd C:\tmp\v4_build
qmake.exe C:\tmp\v4_src_junc\ScopeDemo.pro "CONFIG+=release"
mingw32-make.exe -j8
# 清理时先解除联接：cmd /c rmdir C:\tmp\v4_src_junc
```

自包含 64 位运行目录部署于 [../outputs/LAN-upper-v4/ScopeDemo.exe](../outputs/LAN-upper-v4/ScopeDemo.exe)。
