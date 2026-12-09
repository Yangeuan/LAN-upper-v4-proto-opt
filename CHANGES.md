# V4 / V3 变更说明 (`LAN-upper-v4` & `wd6522_service_c_v3`)

本目录 `LAN-upper-v4` 基于 `LAN-upper-1124-v3` 独立演进生成 V4 工作台版本，所有 V2/V3 源码目录与发布包保持零改动。

## FFT 点数和频率范围

- FFT 可选自动或 1,024 至 65,536 个连续样点。频谱显示实际点数和频点间隔。
- 可指定起止频率或使用滚轮缩放，双击恢复全频段。频率范围调整只重绘频谱。

## 功能菜单、位移读数与关于窗口

- 顶栏合并后的菜单命名为「功能」。通道徽章以带符号的电压数值显示垂直位移，例如 `−0.3 V`。
- 「关于」使用 WD6522 Windows 项目中的云索科技标识，并列出功能、采样参数和板卡量程。

## 叠加纵轴与视图菜单

- 多路叠加共用固定网格与时间轴，左侧保留零位标记，底部显示档位和垂直位移格数。单路及共轴显示纵轴数字。
- 合并「视图」和「分析」。运算、FFT、光标、协议解码和测量功能随面板开关启停，可同时使用多个面板。

## 面板边界与拖动提示

- 加强停靠面板、参数框与分屏的蓝灰色边界，活动屏保持可辨认的细边框。
- 停靠面板和分屏的拖动分隔条加宽至 7 像素，悬停时轻微提亮。面板标题栏显示拖动握柄，固定后降低握柄亮度。

## 分析工作台更新

- 「视图」中的运算、FFT 频谱和光标各自独立停靠。运算保留 M1 和参考波形，FFT 面板包含频谱及其参数，光标面板负责多组光标与跟踪。
- 「分析」中的测量表、运算、FFT、光标和协议解码可进入独立工作区。运算和光标位于右侧，测量、频谱和协议解码位于波形下方。再次选择已勾选的工作区，可返回进入分析前的布局。
- 「视图」与「分析」均提供协议解码子菜单，包含串口、429、1553、SPI、CAN、I²C。串口使用现有解码器，其余入口显示预留页。
- 统一「垂直档位」「垂直位移」用语。独立垂直模式下可拖动 M1 零位标记，或选中 M1 后上下拖动绘图区，运算面板同步显示位移。
- 旧版停靠布局使用新版默认排布初始化。各面板可重新停靠、浮动和保存布局。

## V4.3 更新说明（触发位置预设 10%/50%/90% + 顶栏与大厂主控按钮重构 + 坐标负号与按钮裁剪修复 + 全窗口停靠防变形自适应）

1. **新增「触发位置（Horizontal Reference）」预设 `靠左 10% / 居中 50% / 靠右 90%` (`MainWindow.{h,cpp}`, `mainwindow_ui.cpp`, `waveformwidget.{h,cpp}`, `scope_quick_bar.{h,cpp}`)**
   - 对齐 Tektronix / Keysight / PicoScope 水平触发参考标准：示波模式采集规格栏新增 `触发位置` 选择（`靠左 10%` 适合串口/总线突发长包留 90% 采触发后数据、`居中 50%` 通用对称调试、`靠右 90%` 故障前历史回溯），支持配置记忆与预设导入导出。
   - 时基调节、实时滚轮缩放、点击 `▼T0` 按钮、双击画布及 `自动设置` 均自动锚定于当前设定的触发参考比例，`computeScopeCapturePlan()` 在固定存储深度下按对应预触发比例分配采样长度。
2. **重设计顶部双层仪器栏与大厂主控按钮（`Run/Stop` · `Single` · `Autoset`）(`mainwindow_ui.cpp`, `scope_quick_bar.cpp`, `dock_title_bar.{h,cpp}`)**
   - **顶栏精简去旧**：重构第一行系统栏（左：紧凑设备状态与 IP 胶囊；中：发光激活态模式切换；右：视图分屏与布局预设，自动收起仅在多分屏下有意义的「屏通道/联动」下拉框，将测量区间移入「测量表」自身工具条）；第二行改为弹性卡片式采集会话栏（无悬挂分隔线与溢出折叠）；「常规」控制栏停靠于顶/底时改用 18px 侧边手柄条替代原占满全宽的 24px 标题栏，并限制仅顶/底停靠或浮动，避免窄侧边挤压旋钮。
   - **大厂仪器级主控按钮**：按 Tektronix / Keysight / Rigol 中文标准重设计为带实时发光状态牌（`STOP / RUN / WAIT / SINGLE / TRIG'D / REPLAY`）的高辨识度主控组：**`▶ 运行 / ■ 停止`**（翡翠绿/绯红高对比背光键）、**`⇥ 单次`**（琥珀金单次触发键）、**`⚡ 自动设置`**（冰青色 Autoset 键，明确区分于“自动触发”）。
3. **修复 `▼T0` 按钮裁剪与波形纵坐标负号缺失 (`scope_quick_bar.cpp`, `waveformwidget.cpp`)**
   - 修正 `Zoom` 旁 `▼T0` 按钮因固定尺寸 `24×22` 与内边距冲突导致的文字/边框裁剪，统一各旋钮与步进键高度及无上下箭头内边距样式。
   - 波形画布左留白由 `56px` 拓宽至 `68px`，纵横坐标刻度统一改用 `Consolas` 字体与全宽数学负号 `−`（`U+2212`）配合防裁剪绘制，彻底解决负电压刻度负号缺失与被通道基线标遮挡问题。
4. **全停靠窗跨区域拖拽防变形自适应 (`measure_panel`, `protocol_panel`, `protocol_dock_widget`, `channel_inspector`, `parameterpanel`, `calc_fft_dock_widget`)**
   - 移除 `测量表` 与 `协议解码` 表格遗留的 `156px / 168px` 固定最大高度限制，使表格在侧边高停靠、拉高底栏或独立浮窗时完整铺满，并为 `测量表` 增加窄宽度自动切换可横向滚动列宽防挤压省略；`通道管理`、`采集·显示`、`运算·FFT`、`协议解码` 均支持按宽高比自动切换「上下堆叠 ↔ 左右分栏/多列卡片」布局。

## V4.2 更新说明（全缓冲串口流式解码 + 不乱跑实时滚轮锚点 + 存储深度保底）

1. **全缓冲分块流式协议解码（彻底消除放大失真与 262,144 点 / 256 字节截断）(`serial_decoder.{h,cpp}`, `protocol_decode_controller.{h,cpp}`)**
   - 新增 `SerialDecoder::decodeRawCapture()`（含跨块连续 `StreamChannelConditioner` 滤波与交流去偏）直接对静态/定长捕获全量原始样点分 `65536` 点分块喂入 `SerialBusStreamDecoder`，彻底去除 `WaveDataView` 对窗口提数及 `262,144` 点的截断上限，并将 `buildPackets()` 单包上限提升至 `4096` 字节（如 `9600 bps` 连续 `256+` 字节完整归为 1 包且运行中放大看 1 位细节仍保留全部协议列表、`0` 缓存未命中）。
   - 优化分段预览防闪烁与 `自动阈值 / 自动波特率` 大缓冲回退扫描（当放大至空闲间隔时自动在完整捕获缓冲首段活动脉冲上探测）。
2. **修复运行期滚轮/刷新乱跑与双击跳转 (`waveformwidget.cpp`)**
   - `syncViewportToCapture()` 仅迁移视窗展示而不再把短暂截断结果反向覆盖用户的 `m_desiredHPosMs`；`zoomTimeScale()` 先基于理想未截断锚点计算 `m_desiredHPosMs`。
   - 实时采集中主画布滚轮始终以 `T0`（屏内）或屏中线为锚点缩放时基而不随鼠标横向偏移；开启 `Zoom` 时主区滚轮直接围绕鼠标锚点调节 `2×..500×` 倍率，不改动硬件采集窗；双击 `▼T0` 或空白波形区统一执行 `resetHorizontalPositionToZero()` 回归 `T0 居中`。
3. **新增示波模式「存储深度」与智能免重启保护 (`MainWindow.{h,cpp}`, `mainwindow_ui.cpp`, `acquisition_controller.h`)**
   - 工具栏提供 `存储深度`（`自动 / 64K / 256K / 512K / 1M..16M`）：选择固定存储深度时运行中向内放大或内部平移不再触发硬件窗口重配（`activeHardwareCoversScopeView`），配合 `350ms` 防抖、`isUserDragging` 重推迟与 `T0` 保留防线，连续采集大包波形稳如真示波器。

## V4.1 更新说明（真示波器极简顶栏：时基 + 左右偏移直接驱动硬件采集窗）

1. **移除「示波模式」采集卡冗余控件，保留手动「采样率」(`MainWindow.{h,cpp}`, `mainwindow_ui.cpp`, `plotarea.{h,cpp}`, `waveformwidget.{h,cpp}`)**
   - **示波模式**：第二行工具栏仅保留 `存盘`、`采样率` 及只读信息徽章 `采集窗 <时长> · <点数> 点/路 · T0 居中`（偏移时实时显示起止范围 `<a ~ b ms>`）；隐藏 `跟随时基`、`每轮时长` 与 `触发偏移` 输入框。
   - **纯示波器水平控制语义**：取消手工时长/预触发双套控制冲突，直接以「常规」区 `ms/div`、`左右偏移 (H-Pos)` 及画布拖拽/`▼T0` 经由 `computeScopeCapturePlan()` 实时推导合法 `sample_len_k` 与 `post_trg_k` 并下发运行中热更新；点击 `T0` 与 `自动` 一键回归 `H-Pos = 0`（50% 预触发居中）；载入旧版配置时不再让历史 `triggerOffsetMs` 污染示波模式。
   - **存储模式（触发采集）**：继续保留手动 `每轮时长` 与 `触发偏移` 输入，兼顾长时录波需求。

## V4.0 更新说明（6 窗口模块化示波器工作台 / 「常规」直接旋钮控制 / 独立协议与运算·FFT 窗 / 自动波特率边界加固）

1. **标准 Windows 顶部「视图(V)」勾选菜单 + 6 大原生可停靠/浮窗窗口 (`MainWindow`, `mainwindow_ui`, `dock_title_bar`)**
   - 取消左侧固定窄条，在顶部标准 `视图(&V)` 菜单集中管理 6 个原生 `QDockWidget`（带 Windows 习惯 `✓` 勾选及 `Ctrl+1..6` 快捷键）：
     - **默认打开**：`常规`（顶置）、`通道管理`（左侧，数据回放时就地平滑切换为回放浏览，主画布与四周窗口零跳动）、`测量表`（底部）。
     - **默认关闭（按需一键打开）**：`采集·显示`（右侧，完整触发详情 + 采集处理 + 绘制/余晖/XY）、`运算·FFT`（右侧）、`协议解码`（底部）。
   - 每个停靠窗配备硬朗工业风 `DockTitleBar`（`固` 位置锁定防误拖、`❐` 一键独立浮窗拖往副屏、`×` 关闭），支持任意方向拖放合并页签、右上工具栏「布局 ▾」presets（`默认示波 / 专注全屏 F11 / 协议调试 / 运算与频谱 / 恢复默认布局`）与 `WD6522ScopeV4` 独立几何布局记忆（首次启动兼容迁移 V3/V2 网络设置）。

2. **「常规」高频直接控制条 (`scope_quick_bar.{h,cpp}`)**
   - 参考 PicoScope / Keysight / TekScope 混合方案：主控（`运行/停止`、`单次`、`自动`、`导出/预设▾`；回放态切换为 `适应全窗/自动量程/截图`）、垂直（焦点通道色块选择 + `V/div` + `基线偏移` + `0` + `独立/统一`）、水平（`ms/div` + 新增 `左右偏移 H-Pos` + `T0` + `Zoom`）、触发胶囊（点击弹出轻量 `TriggerFlyoutPopup` 快速改触发方式/源/沿/脉宽 + 常驻触发电平旋钮与 `50%`）及光标快速切换/拉回/特征吸附入口。
   - **工业风高亮模块标签**：为「垂直（冰青）/ 水平（青绿）/ 触发（琥珀金）/ 光标（冷紫蓝）」配左侧高亮色条与高对比丝印徽章，提亮「偏移」「左右」「采样率」「每轮时长」「触发偏移」与停靠窗标题字色，重点参数一目了然。
   - **双向 `左右偏移 (H-Pos)` 语义**：以屏幕中线相对 `T0` 为 `0.000 ms`（点击 `T0` 归零），支持正负双向调节与待机态/缩小时自由左右平移（负值左移观察触发前、正值右移观察触发后，波形起止端均可平移至屏幕中线），并修正离线/非触发路径负偏移绘制符号。
   - **鼠标悬停滚轮即物理旋钮**：对 `V/div`、`基线偏移`、`ms/div`、`左右偏移 H-Pos`、`触发电平` 安装滚轮旋钮事件过滤器，支持普通滚轮 1-2-5 步进、`Shift+滚轮` 粗调、`Ctrl+滚轮` 微调。

3. **画布坐标系、时基同步与协议跳转彻底重构 (`waveformwidget.{h,cpp}`, `MainWindow.cpp`, `wave_data_view.cpp`, `protocol_decode_controller.cpp`)**
   - **统一 `T0` 时间基准 (`dataRightEdgeMs` + `syncViewportToCapture`)**：消除定长捕获在滚轮缩放、自定义 `触发偏移`（`autoCenterPreTrigger=false`）或重配采集长度后沿用旧缓冲末尾偏移导致的半屏/局部留白（`显示一次占不满一屏`）；无论是否滚轮缩放，每次捕获满足 `dur >= span` 时均强制将视窗夹紧至 `[capStart, capEnd]`，停机态修改 `ms/div` 或开关 `跟随时基` 时立即同步更新 `每轮时长` 与 `触发偏移`。
   - **修复拖动跳飞、Zoom 平移空窗与连采拖拽打架**：重写 `drawChannel()` 按切片索引严格左端对齐绘制，将 `boundedTimeOffset()` 收紧为双向保底保留至少 `min(0.5 * 数据时长, 0.5 * 视窗)` 在屏内，避免拖出 `85%` 空白导致波形突然跳到最右；`Zoom` 概览点选与左键主图 `panTo()` 改用物理中心 `m_panStartZoomCenterMs` 并限制在 `[capStart, dataEnd]` 内接力主窗口平移；新增 `isUserDragging()` 保护，禁止连采刷新或预览轮次在用户拖拽期间覆盖视窗偏移。
   - **协议点击跳转不破坏时基与渐进预览解码（含 `9600 bps` 多字节长报文）**：收紧 `focusTimeRangeMs()` 触发阈值（`fullSpanMs > desiredWindowMs * 1.15`，`factor >= 1.5`）并绝不反向调用 `setView` 修改主 `m_timeScaleMs`，彻底消除 `跟随时基` 缩窄硬件采样长度与长包无法触发 Zoom 的问题；概览重居中同步夹紧在有效采集范围内；修正渐进预览中 `WaveDataView` 按 `preview.received` 提数及 `ProtocolDecodeController` 跳过未传完的空切片，防止预览传输中途清空协议列表。

4. **画布底部通道标签双向交互 (`waveformwidget.{h,cpp}`)**
   - 无论处于「独立」还是「全屏统一」垂直模式，左键单击画布底部 `CHx / M1` 标签直接切换焦点通道并联动「常规」垂直旋钮；双击任意通道标签自动打开并聚焦 `通道管理`（`M1` 则打开 `运算·FFT`）。

5. **运算与 FFT 一体化 (`calc_fft_dock_widget.{h,cpp}`) & 独立协议工作区 (`protocol_dock_widget.{h,cpp}`, `protocol_decode_controller.{h,cpp}`)**
   - **「运算·FFT」停靠窗**将数学通道 `M1`、FFT 参数与实时 `FftPanel` 频谱画布（取消固定 240px 高度上限，支持宽幅左右/窄幅上下自适应布局）、`REF1/REF2` 及完整 `G1..G4` 多组光标整合于同一分析窗口。
   - **协议完全移出右侧参数区**，组建独立 `ProtocolDockWidget`（顶条解码总开关 + 摘要 + 配置一键折叠按钮 + 左/上串口物理层与帧格式配置 + 右/下 `ProtocolPanel` 虚拟化帧/包表并排视图）。

6. **自动波特率探测 3 项边界鲁棒性加固 (`serial_decoder.cpp`)**
   - 降低聚类支持度门槛 `minSupport` 至 `(runs.size() >= 4 ? 2 : 1)`，依靠 `1T..9T` 整数倍评分滤除偶发毛刺，解决 `0x33/0xCC/0xF0` 等稀疏 `1T` 载荷误判一半波特率的问题。
   - 合并低过采样聚类窗口并设匹配容差下限 `qMax(1.0, 0.22 * t)`，修正 `< 4x/位`（如 `460800 bps @ 1 MHz`）场景定量抖动。
   - 在 `scoreCluster` 中剔除长空闲间隔（`> 9.5T`）对分母的稀释并加入非空闲占优门槛，提升稀疏单字节串口报文识别准确度。

---

# V3 变更说明 (`LAN-upper-1124-v3` & `wd6522_service_c_v3`)

本版本基于 `LAN-upper-1123-v2` 与 `wd6522_service_c` 独立演进生成 V3 目录，所有 V2 目录与可执行产物保持零改动。

## 主要新增与重构项

1. **DSP 与测量引擎 (`scope_dsp.h/cpp`)**
   - 实现通道调理链路：`DC / AC / GND` 耦合、硬件 AC 协商防重复过滤、探头倍率换算、物理反相、2 阶 Butterworth 数字低通限带滤波。
   - 实现高分辨率均值盒式滤波（HiRes）、加窗 Sinc 正弦插值重建、数学运算 `M1`（`A-B / A+B / A*B / dA/dt / ∫Adt / LowPass`，自动推导物理单位如 `V × A = W`）、Cooley-Tukey Radix-2 FFT（5 种窗函数 + dBV/Vrms + 抛物线插值 Top-3 峰值）。
   - 实现基于直方图 `Vbase / Vtop` 的 14 项波形参数自动测量（含过冲、上升/下降时间、±脉宽、占空比、交流 RMS）、双通道中值上升沿延迟与相位差测算，以及 Welford 在线统计累加器（`平均 / 最值 / 标准差`）。

2. **数据模型扩展 (`waveformmodel.h/cpp`)**
   - 新增 `TrigMode::PulseWidth`、触发释抑 `holdoffMs`、硬件/软件 AC 状态标记。
   - 每通道独立 `displayVoltPerDiv`、`displayOffsetV`、自定义 `alias`、`probe`、`unit`、`coupling`、`inverted`、`bwLimitHz`。
   - 支持 `Sample / PeakDetect / Average / HiRes / Envelope` 采集处理（带 32 位内存 48 MiB 安全封顶限制）及 2 个参考波形插槽 `REF1 / REF2`。

3. **协议与采集控制器 (`frame_def.h`, `tcp_comm_manager.h/cpp`, `acquisition_controller.h/cpp`)**
   - 定义 `CMD_SET_CH_COUPLING (0x66)` 与 `CMD_SET_TRIG_EXT (0x67)` 及能力位 `0x08 / 0x10`。
   - 修正高倍率探头与反相通道下触发门限及引脚精确触发点换算对齐。
   - V2 旧设备兼容降级：自动跳过 `0x66 / 0x67`，启用上位机数字 AC 与软件脉宽筛选重采机制。
   - `wd6522_service_c_v3` 新增 `ac_mask`、`pulse_bot_01us`、`pulse_top_01us`、`holdoff_us` 参数存储、下发 `WDDAQ2_SetACDC` / `WDDAQ2_SetPlusWidth` 及触发释抑再布防门控。

4. **渐进披露 UI 重构 (`channel_inspector`, `parameterpanel`, `measure_panel`, `fft_panel`, `waveformwidget`, `plotarea`, `MainWindow`)**
   - 左侧 32 路单行紧凑通道栏 + 单通道检视卡（高级探头/滤波区默认折叠）。
   - 示波器画布支持每路独立 `V/div`、左侧可拖拽 `1▶` 基线箭头、底部各路档位徽章、可拖拽/双击居中的 `▼ T0`、Zoom 双视窗、余晖、XY 李萨如及 `CursorTrack` 跟踪光标。
   - 右侧紧凑三页签面板，默认折叠次级控件；隐藏式 `FftPanel` 与默认 6 指标可定制测量条；支持慢时基自动 Roll（`>= 100 ms/div`）、`50%` 触发电平、`回到 T0`、运行中锁定量程与采样率。
   - 新增 CSV 表格、PNG 波形截图、`.wdcfg` JSON 预设导入导出及独立 `WD6522ScopeV3` 自动状态记忆（首次启动兼容迁移 V2 网络设置）。

## V3.1 更新说明（时基 Roll 默认策略 / 前端极简精简 / 脉宽触发对齐与下位机加固）

1. **取消 >1 s 自动强制切 Roll（`MainWindow.h/cpp`, `parameterpanel.cpp`）**
   - `m_autoRollEnabled` 默认值改为 `false`（预设版本号升级至 `version = 4`，旧 `version = 3` 自动迁移为关闭；主动勾选「慢时基自动滚动 (Roll ≥ 100 ms/div)」后仍可按需启用并记忆）。
   - 时基大于等于 `100 ms/div`（即屏幕总时长超过 `1 s`）时默认继续保持定长触发采集（配合长采集窗口最高 `16,384 K` 点/通道）。

2. **通道设置精简，仅保留「通道反相」(`channel_inspector.h/cpp`, `MainWindow.cpp`)**
   - 移除「高级前端设置」折叠抽屉以及探头倍率、物理单位、带宽限制控件；将「通道反相 (Invert)」直接放入左侧通道检视卡，并在反相切换涉及当前触发源时触发运行中热更新。
   - 载入旧配置/预设时强制归一化 `probe=1.0`、`unit="V"`、`bwLimitHz=0`，防止残留隐藏参数影响波形或触发；运行中仍严格锁定输入量程与采样率。

3. **脉宽触发稳定性修复与硬件联调验证（`scope_dsp.h/cpp`, `acquisition_controller.cpp`, `wd6522_service_c_v3/acquisition/board.c`）**
   - 修复脉宽触发亚采样点对齐极性反转：WD6522 硬件脉宽比较器在脉冲结束沿锁存触发（正脉冲 `FRAME_TRIG_EDGE_POS_PULSE=8` 对应下降沿，负脉冲 `FRAME_TRIG_EDGE_NEG_PULSE=4` 对应上升沿），修正 `fallingPin` 判定逻辑并扩大搜索窗口至 `±64` 样点。
   - 新增 `ScopeDsp::refineTriggerCrossing()` 施密特迟滞过零检测与局部最小二乘线性斜率拟合，并同步为旧版回退路径 `measurePulseWidthAtIndex()` 增加局部迟滞，消除慢斜率波形受 ADC 热噪声导致的过零抖动与毛刺误判。
   - 下位机 `wd6522_service_c_v3/acquisition/board.c` 限定 `WDDAQ2_SetChTrg` 配置范围至硬件支持的 `0..7` 通道并在定长启动日志记录 `pulse_01us` 与 `holdoff_us`。
   - 实机验证（192.168.0.81 WD6522 板卡）：正/负脉宽在 `1 MHz / 500 kHz / 100 kHz`、`0 V / ±1 V`、`±5 V / ±10 V` 多组条件下 `120/120` 轮全部精确触发（对齐后残余电压偏差 `[-16.6, +19.8] mV` @ `500 kHz~1 MHz`），越界脉宽 `0/30` 误触发，`2.097 s`（`2048K` 点）超 1 s 定长触发一次通过；Qt Test `v3_test.exe` 全项通过。

4. **界面文字与触发区精简（`parameterpanel.h/cpp`, `channel_inspector.cpp`, `MainWindow.cpp`）**
   - 移除触发面板中的「高级触发 (释抑 Holdoff)」折叠区及释抑输入框，旧配置载入时自动将 `holdoffMs` 归零。
   - 去掉「通道反相」「局部放大窗」「采集模式」「插值绘制」「FFT 窗函数」「参考波形」「慢时基自动滚动」等控件文字后的英文括号后缀，统一纯中文表述。

## V3.2 更新说明（下位机 XDMA C2H 流水线自适应修正 / 上位机通道序号统一从 0 开始）

1. **下位机连续采集跨通道错位/不同步根因修复（`wd6522_service_c_v3/sdk_src/{global.h, YSEPCSFunction.h, YSEPCSFunction.c, WDDAQ2.c}`）**
   - **根因定位**：通过裸 XDMA C2H Probe 验证，WD6522 FPGA DDR3->XDMA C2H 桥路存在可变深度 `D` 页（`D * 4096 B`）FIFO 流水线阶段（重启/上电后实测观测过 `D=1` 与当前 `D=3` 两种深度），每次 DMA 传输前 `D` 页返回上一轮读取残留的尾页，`D..M-1` 页才是目标 SDRAM 地址数据。原版仅针对定长 4096 样点预留预充偏移，导致连续多通道切换及多页读取发生通道残留串扰与错位。
   - **方案实现**：新增 `WDDMA_ProbePipelinePages()` 在建连（必要时带冷启动短采集回退）及每次 `WDDAQ2_ImmSample` / `WDDAQ2_EnTrg` 启动前动态探测并锁定 `global_ptr->dma_pipe_pages`；重写 `WDDMA_ReadMemData()` 支持任意 `D` 页多页后缀冲洗及通道 32 MiB 边界 `area_end` 回卷安全冲洗（通过 `area_start` 定长读回吐残留页，永不越界读取相邻通道）。
   - **实机验证（192.168.0.81，CH0/CH2/CH4 接入同源 1 kHz 方波，CH1/CH3/CH5~7 空载）**：自动识别 `[WDDAQ2] detected XDMA C2H pipeline depth=3 pages (12288 B)`；`libWDDAQ2.so` 与 `wd6522d` 零编译警告，离线 `protocol_smoke.py` / `trigger_policy_smoke.py` 全通过；实机连续采集（`0x15` 1M/100k、`0x09`、`0xFF`、32 路 1MHz 64 MB/s 连续 5.20 s、`16,777,216` 跨 32 MiB 回绕边界）与定长采集（`4K~32K`、`0x15`/`0x0F`/`0xFF` 软触发及上升沿硬触发）均实现零延迟 `min_corr0 >= 0.99993`、零周期异常、零串扰，两次服务重启均稳定自动探测并复测通过。

2. **上位机 V3 通道序号统一从 0 开始（`LAN-upper-1124-v3`）**
   - 统一 `CH0..CH31`（触发源 `CH0..CH7`，画布基线标尺 `0..31`，测量条 `CH0/CH2..`，数学运算默认 `CH0 / CH1`、FFT/光标跟踪及状态栏/日志标签），同时保留二进制 `.bin` 文件头触发源 `1..8` 的磁盘兼容编码与 `屏 1`、`X1/X2`、`Y1/Y2`、`M1`、`R1/R2` 编号不变。
   - Release 版 `ScopeDemo.exe`（`905,216 B`）零错误零警告编译通过，Qt Test `v3_test.exe` 全部 `7/7` 用例通过。

## V3.3 更新说明（存储模式 TCP 实时降采样预览，消除 5 秒刷新卡顿）

1. **协议扩展（`frame_def.h`）**
   - 新增能力位 `FRAME_TRIGGER_OPTION_SMB_PREVIEW (0x20)`、配置命令 `CMD_SET_SMB_PREVIEW (0x68)` 与实时预览数据帧 `CMD_PREVIEW_DATA (0x23)`（`smb_preview_cfg_t` 8 B、`preview_header_t` 26 B），保持 V2 旧版协议与 `modes_smoke.py` 完全兼容。

2. **下位机非阻塞有界预览（`wd6522_service_c_v3`）**
   - 在写满速无损 SMB 录像的同时，按 ~50 ms 节拍对指定预览通道执行有符号 `int16` min-max 峰值保持降采样（连续模式带宽上限可控、定长模式自适应封顶），通过 `TIOCOUTQ < 64 KiB` 拥塞跳过保护确保预览永不阻塞磁盘写盘与 XDMA 采集。

3. **上位机实时渲染与峰值保真绘图（`LAN-upper-1124-v3`）**
   - `TcpCommManager` / `AcquisitionController` 对支持 `0x20` 能力位的设备在存储期间启用 `0x68/0x23` TCP 实时预览；采集运行期间不再轮询未发布分段目录（规避 Windows SMB2 默认 5 秒 `FileNotFoundCache` 负缓存卡顿），仅在停止/完成通知后通过 `SmbReadRequest::endOnly` 一次读取 `record.end`。
   - `WaveformWidget::drawIndexedChannel` 为大跨度多通道降采样接入极值保持绘制，避免偶步长丢失峰值或脉冲边沿。
   - 实机与测试验证：连续存储 `0x15` 1M 预览平均刷新间隔 **`6.9 ms`**（最大 `8.9 ms`），32 路 1M 满速 `64 MB/s` 存储平均间隔 **`17.1 ms`**（零溢出），多轮触发与 `2048K` 长采集渐进预览全部通过；离线 `protocol_smoke.py`、`trigger_policy_smoke.py`、`modes_smoke.py --stub` 及 Qt Test `v3_test.exe` 全项通过。


## V3.4 更新说明（通过 SMB 查看设备剩余容量）

1. **下位机发布容量元数据 (`wd6522_service_c_v3`)**
   - 在 `storage/storage.c` 中新增 `storage_publish_space()` 与 `storage_tick_space()`，通过 `statvfs()` 统计总容量、已用空间、磁盘剩余、安全预留 (`--reserve-mib`) 及可录剩余，采用 `.tmp` + `rename()` 原子写入 SMB 共享根目录的 `storage_info.json`（带节流防频繁写盘，在启动、5 s 巡检变化、`CMD_STOP_ACQ`、`CMD_DELETE_DATA`、`CMD_QUERY_STORAGE` 及各采集结束路径自动更新）。
2. **上位机异步读取与实时展示 (`LAN-upper-1124-v3`)**
   - `smb_record_reader.{h,cpp}` 新增 `SmbStorageInfo`、`readSmbStorageInfo()` 与 `formatStorageBytes()`；针对 Windows SMB2 Read Lease 缓存导致 `storage_info.json` 短时间内延迟刷新的现象，在 Windows UNC 路径读取后叠加 Win32 `GetDiskFreeSpaceExW` 实时磁盘容量，实现 `0 ms` 延迟同步更新。
   - 在状态栏常驻可点击「设备剩余: 可录 / 总」指示（< 2 GiB 琥珀色、< 512 MiB 红色告警）、`网络 → 查看设备剩余容量...` 详情弹窗（含占用进度条、各分项容量与按当前通道数/采样率换算的预计可录时长及手动刷新），以及 `RecordReplayPanel` 设备记录页同步显示。
   - 实机与测试验证：下位机 `-Wall -Wextra -Wconversion -Wshadow` 零警告编译并通过离线 `protocol_smoke.py` / `modes_smoke.py --stub` / `trigger_policy_smoke.py` 全套回归；Qt Test `v3_storage_test.exe` `7/7` 全通过，实机验证 `+8 MiB` 写入与删除后 SMB 容量查询即时精准增减 `8,388,608 B`。

## V3.5 更新说明（多选删除 / 本地下载 / 多格式回放 / 大跨度时间缩放流畅优化）

1. **记录多选删除与本地异步下载 (`LAN-upper-1124-v3`: `record_replay_dialog.{h,cpp}`, `smb_record_reader.{h,cpp}`)**
   - **多选删除**：`RecordReplayPanel` 记录树启用 `ExtendedSelection`（`Ctrl / Shift` 多选），支持一键确认并通过 `CMD_DELETE_DATA (0x56)` 串行队列批量删除已连接设备共享目录中的记录（触发运行记录含全部轮次；子触发轮次不可单独误删），显示实时进度与部分失败明细，完成后自动刷新列表与剩余容量。
   - **下载到本地**：新增异步 `downloadSmbRecords()` 与「下载到本地... / 取消下载 / 打开本地目录」交互及进度条，完整保留 `<id>/record.json`、`record.end`、`seg-*.bin`、`seg-*.ovw`、`rounds.done`、`round-*/`、`trigger.event` 目录结构并自动过滤 `.tmp` / `.part` / `.round.tmp` 临时文件；下载完成可一键切换至本地目录离线回放。

2. **多格式波形回放扩展 (`MainWindow.{h,cpp}`, `datasource.{h,cpp}`, `smb_record_reader.{h,cpp}`)**
   - 扩展 `文件 → 打开回放...` 对 `.bin`、`CSV 波形表格 (*.csv)`、`.raw`（支持 `CHxx.raw` 多通道联合载入与同目录 `record.json` 量程/采样率自动识别）、`record.json` 设备记录元数据及 `seg-*.bin`（自动关联同级或上级触发运行的 `record.json` 切换至设备记录回放，无元数据时亦支持单分段独立回放）的支持。
   - 新增 `文件 → 打开本地记录目录...` 及设备记录页的 `导出 CSV 表格 (.csv)...` (`exportSmbRangeCsv`) 支持。

3. **大跨度时间缩放卡顿根治 (`wd6522_service_c_v3/storage/storage.c`, `smb_record_reader.{h,cpp}`, `waveformwidget.cpp`, `parameterpanel.cpp`, `record_replay_dialog.cpp`)**
   - **下位机极值索引边车 (`seg-XXXXXXXX.ovw`)**：下位机在写入 `seg-*.bin` 的同时按 `256` 点为桶同步计算每通道有符号 `int16` min/max 极值并原子发布 `44 B` 文件头 `WDOV` 边车文件（单段体积缩小约 128 倍，删除记录时随目录一并清理）。
   - **上位机多分辨率读取、本地磁盘缓存与渐进调度**：
     - 放开 `WaveformWidget::boundedTimeScale` 与 `TimebaseSpinBox` 对 `1,048,576` 点视窗的硬性截断（支持直接拉长至全记录时域跨度，`最高 1,000,000 ms/div`）。
     - 改进 `readSamples()`：提前结束尾块校验扫描，且仅查看少数通道时通过 `file.seek()` 仅读取可见通道切片（最高减少 32 倍 SMB 读盘流量）。
     - 新增 `SmbReplaySpan::bucketPoints`、`SmbOverviewCache` 内存 + 本地磁盘 `.ovw` 缓存、任意跨度 min/max 峰值保真读取（优先命中下位机 `seg-*.ovw` 与本地缓存，无 `.ovw` 的历史大记录按每批 4 段渐进生成并先用首块快览毫秒级出图）、请求取消令牌及测量任务延后避让（250 ms 防抖并在视窗重绘时自动取消挂起测量），消除缩放平移堆积卡顿。
   - **验证结果**：
     - 上位机 Qt Test `v35_features_test.exe` 全部 **`6/6`** 用例通过（实测 `3,000,000 点 × 4 通道` 大跨度全景命中本地缓存与 `seg-*.ovw` 边车读取耗时均为 **`0 ms`**，精准保留单点 `±20000` 尖峰并完成 `WaveformWidget` 渲染、CSV 往返精确度、多通道 `.raw` / `record.json` / 独立 `seg-*.bin` 与异步下载/取消验证）；Release 版 `ScopeDemo.exe` (`1,058,304 B`) 零警告零错误编译通过。
     - 下位机 `wd6522_service_c_v3`（`-Wall -Wextra -Wconversion -Wshadow -std=c11`）在 WSL Ubuntu 下零警告零错误编译并通过离线 `protocol_smoke.py`、`modes_smoke.py --stub`、`trigger_policy_smoke.py` 及 Python `.ovw` 精度与 `CMD_DELETE_DATA` 删除验证；当前构建机网络中 `192.168.0.81` 处于离线状态，下位机在线重编部署及 192.168.0.81 实机测速待板卡联网后执行。

## V3.6 更新说明（存储模式大块 DMA 读卡与连续存储按页攒批）

1. **存储模式大块 DMA 读卡（`wd6522_service_c_v3`: `service_types.h`, `main.c`, `acquisition/board.{h,c}`, `acquisition/acquisition.c`）**
   - 实时直传模式保持 `8192` 点/块低延迟；存储模式下按下位机启用通道数自适应放大每块点数至 `65536 .. 262144` 点/通道（总块上限约 `4 MiB`、严格按 `2048` 点即 `4 KB` DMA 页对齐，并受 `32 MiB` 单段上限约束），显著摊薄 `WDDMA_ReadMemData()` XDMA C2H 流水线冲洗开销与循环 `statvfs()` 频率。
   - 放宽 CLI `--block-points` 上限至 `ACQ_MAX_BLOCK_POINTS (262144)` 并新增可选 `--storage-block-points N`（默认 `0` 自动）。

2. **连续存储按页攒批与零丢样 STOP 收尾（`wd6522_service_c_v3/acquisition/board.c`, `acquisition.c`, `protocol/command.c`, `transport/transport.c`）**
   - 连续存储非回传模式下按采样率与预览节拍计算页对齐攒批阈值（无预览上限 `100 ms`、有预览按 `preview_ms` 夹紧在 `10..100 ms`），利用 `board_poll_timeout_ms()` 调度读取并在积压时自动切换最大块全速追赶；收到 `CMD_STOP_ACQ` 时置位 `stream_draining` 立即完成零丢样排空收尾。

3. **上位机存储分段块上限同步放宽（`LAN-upper-1124-v3/smb_record_reader.cpp`）**
   - 将 `smb_record_reader.cpp` 中的 `kMaxBlockPoints` 由 `16384` 同步提升至 `1048576`（保留段总长、剩余文件长度及 `32 MiB` 单段校验）。

## V3.7 更新说明（数据回放界面缺陷修复与示波器风格升级）

1. **回放与下位机记录查看界面缺陷修复（`MainWindow`, `parameterpanel`, `waveformwidget`, `fft_panel`, `measure_panel`, `record_replay_dialog`）**
   - 顶栏升级为三段式切换栏「示波模式 | 存储模式 | 数据回放」，回放页中彻底隐藏实时专属的「存盘 / 采样率 / 采集方式 / 每轮时长 / 触发偏移」控件及空占位，提供专用回放工具栏（返回实时、设备记录、本地目录、打开文件、适应全窗、自动量程、回到 T0、导出 BIN/CSV、截图、测量表）与文件回放通道面板头部。
   - 打通 `m_replayParamPanel` 全量信号接线：修复回放模式下垂直档位/基线偏移/统一与独立控制、回到 T0、Zoom 开关与缩放、折线/正弦/采样点绘制、XY 李萨如、光标跟踪、Math 数学运算、REF 参考波形与 FFT 实时频谱分析。
   - 概览全景支持独立 Zoom、Dots 绘制与完整缩放视窗读取；修复打开本地目录时错误显示“设备剩余：不可用”的问题，改为清晰展示「本地记录目录 · 离线回放」；修复回放截图水印误读实时采样率/触发状态及自动量程复用实时通道掩码的问题。

2. **台式数字示波器视觉与控件规范化（`scope_icons.{h,cpp}`, `channel_inspector`, `parameterpanel`, `main.cpp`, `MainWindow`）**
   - 新增全矢量 HiDPI 自绘图标库 `ScopeIcons`，为模式栏、运行/停止（红绿双态指示）、单次、自动设置、强制触发、50% 电平、触发边沿/脉宽、回到 T0、局部放大、适应全窗、光标、数学运算、FFT 频谱、冻结参考、清空/删除、导入导出及设备磁盘容量状态按钮统一配图标。
   - 将零散下拉/复选框升级为高对比度分段胶囊开关（如 `DC | AC | GND` 耦合开关、`全部 32 路 | 已启用`、`YT 时域 | XY 李萨如`、`软件 | 边沿 | 脉宽`、触发策略与极性开关），并修复触发参数行隐藏后 `QFormLayout` 标签残留及小高画布 Y 轴刻度像素取整抖动问题。

## V3.8 更新说明（500G 硬盘持久化与双独立自启服务 + 统一连接与 SMB 共享目录选择）

1. **下位机 500G NVMe 硬盘持久化、优先路由与双独立自启服务（`wd6522_service_c_v3` & `192.168.0.81`）**
   - 将板卡 500G NVMe 分区 `/dev/nvme0n1p1`（`UUID=0083fd6c-3ee7-4428-a05c-458dd5a158b6`, `ext4`）按 UUID 持久化挂载至 `/mnt/wd6522_disk`（含 `nofail,noatime,x-systemd.device-timeout=5s` 防掉盘阻塞开机，并注释失效的旧挂载点），保留原有空盘数据不格式化。
   - `storage/storage.c` 中的 `storage_mkdir_if_missing()` 支持逐级创建父目录；`start.sh`、`debug.sh` 与 `deploy/wd6522-service.sh` 默认优先使用 500G 盘 `/mnt/wd6522_disk/wd6522_records`，当硬盘未挂载或不可写时自动回退至本机内置目录 `/home/topeet/CDYS_SHARE/records_c`。
   - `/etc/samba/wd6522_shares.conf` 由服务启动脚本动态生成与校验并热重载 `smbd`：默认共享 `WD6522_RECORDS` 指向当前激活盘（500G 盘或本机回退），同时保留固定共享 `WD6522_LOCAL` 指向本机存储供随时查阅/下载。
   - 新增两套完全独立的脚本与 `systemd` 服务：PCIe 驱动自启（`deploy/wd6522-driver.sh` + `wd6522-driver.service`，修复 `/proc/devices` 匹配 `YSDriver_PXIE|xdma`）与采集程序自启（`deploy/wd6522-service.sh` + `wd6522d.service`，仅声明顺序 `After=` 无硬依赖 `Requires=`），用户可各自独立启用/取消开机自启或启停。

2. **上位机统一连接弹窗与点击选择设备共享目录（`LAN-upper-1124-v3`: `connection_settings_dialog.{h,cpp}`, `smb_record_reader.{h,cpp}`, `record_replay_dialog.{h,cpp}`, `MainWindow.{h,cpp}`）**
   - 左上角连接条新增 `⚙ IP:Port` 一键设置按钮（`网络 → 连接与共享设置...` 同步打开同一界面），用 `ConnectionSettingsDialog` 替换原有的三次连续 `QInputDialog`：同一界面同时编辑 IPv4 与 TCP 端口并支持一键连接/重连。
   - 新增异步 Win32 `NetShareEnum`（`netapi32.lib`）远程 SMB 共享目录枚举 `listRemoteSmbShares()`，连接设备或打开设置后自动读取目标设备共享目录并渲染为双行可点击卡片列表（优先高亮推荐 `WD6522_RECORDS`），点击列表项即选定存储/回放共享路径，彻底告别手动输入 UNC 路径；并在 `RecordReplayPanel` 路径栏新增紧凑共享目录快捷选择下拉按钮。

3. **实机与自动化回归验证（`192.168.0.81` + Windows 上位机）**
   - 下位机 V3（`-Wall -Wextra -Wconversion -Wshadow -std=c11`）在 `192.168.0.81` 原生零警告编译通过，`protocol_smoke.py`、`modes_smoke.py --stub`、`trigger_policy_smoke.py` 全部通过；实测驱动冷卸载重载、单独启停服务不影响驱动、`storage_info.json` 报告 `491,106,533,376 B`（`457.4 GiB`），Windows `net view \\192.168.0.81` 正常可见 `WD6522_RECORDS`、`WD6522_LOCAL` 与 `CDYS_SHARE`。
   - 上位机 Release `ScopeDemo.exe` 零警告零错误编译通过，`v37_ui_test.exe`（`testToolbarAndModeBarTransitions`、`testReplayParamPanelControlsAndZoomFft`、`testOscilloscopeSegmentedControls`、`testConnectionAndSharePickerLiveBoard`、`captureVisualSnapshots`）全项通过。

## V3.9 更新说明（大跨度数据回放「适应全窗」与画布渲染极速优化 + 精确切片尾块校验修复）

1. **核心画布渲染重构与静态底图缓存（`LAN-upper-1124-v3/waveformwidget.{h,cpp}`）**
   - **定位首要卡顿根因**：原 `drawRecordChannel()` 使用非装饰宽笔 `QPen(color, 1.2)` 绘制 2048 桶 × 2 顶点 × 多通道的上万条 180° 尖角全高折线，在 Windows 软件光栅引擎下每帧强制触发 `QStroker` 斜接多边形扫描细分，仅 3 路全窗渲染即耗时 **`614.75 ms/帧`**（不足 `1.6 FPS`），且每次悬停、光标拖动、框选或刷新均全量重绘。
   - **极速整数像素列直绘**：`drawRecordChannel()` 与 `drawSeriesTrace()` 统一改用 `cosmetic` 1px 方头笔（`QPen(color, 0)`）并将纵坐标严格夹紧至绘图区边界；高密度概览桶与百万点原始波形按单调递增坐标归约为每整数像素列一组 `[minY, maxY]` 垂直线与连续桥接 `QLine`，再一次性批量调用 `QPainter::drawLines()`；离线百万点 HiRes 通道新增 `m_offlineCondCache` 调理缓存免去每帧重复滤波。
   - **静态波形底图 `QPixmap` 缓存**：在回放及停止态启用 `m_traceCache`（HiDPI DPR 感知），仅在记录、窗口数据、时基/垂直档位、偏移或缩放框中心变化时重绘网格与波形，光标移动、焦点切换及 Shift 框选直接命中缓存并零冗余重绘；同步优化 `fitReplayToWindow()` 消除 `zoomStateChanged` 与 `viewChanged` 双重请求。

2. **大跨度快速测量、中跨度 `.ovw` 命中与尾块校验修复（`smb_record_reader.{h,cpp}`, `record_replay_dialog.cpp`, `MainWindow.cpp`）**
   - **`measureSmbRange` 分层加速**：`<= 1,048,576` 点保持原始全量精确扫描；超过 `1M` 点时直接遍历 `.ovw` 边车计算 **100% 精确全局 Min/Max/Vpp**（首尾非 256 对齐边界用 `readExactWindow` 精准补齐），并按 16 段均匀连续切片（含 64K 中点片段）高速估算均值/RMS/频率，扩展 `SmbChannelMeasurement::{statPoints, overviewFast}` 并在测量表悬浮提示明确标注。
   - **中跨度与 UI 防抖优化**：将 `readSmbReplayWindow` 使用 `.ovw` 阈值下调至 `desiredBucket >= 128`；`RecordReplayPanel` 按画布宽度自适应 `targetBuckets`（`1024` / `2048`）、仅在切换记录或通道掩码时立即清空测量表、去重 `m_windowStatus` 文本更新并将窗口防抖缩短至 `30 ms`；`MainWindow::refreshScopeSummary()` 仅在实时页更新 `updateCaptureTiming()`。
   - **修复 `readSamples()` 部分分段尾部校验误报（`smb_record_reader.cpp`）**：修正 `validateTail == true` 时在分段末尾块且已超过目标终点 `end`（或切片通道读完未跳转）情况下漏掉 `file.seek()` 导致 `"分段尾部存在多余数据"` 误报的缺陷。

3. **实测验证（基于本地数据集 `data\1`：19 段共 19,240,960 点 × 3 路 @ 1 MHz）**
   - Release 版 `ScopeDemo.exe` 零编译警告通过（`1,238,016 B`），Qt Test `v39_test.exe`（`testRealData1FitAndRenderPerf`、`testRealData1MeasureAccuracyAndPerf`、`testOfflineLargeFileHiResPerf`、`testMainWindowFullFitWorkflow`）全部通过并完成截图目检：
     - **全窗渲染耗时**：原 `QPen(1.2)` `614.75 ms/帧` 降至冷缓存 **`3.22 ms/帧`**（提速 **191×**）、热缓存光标重绘 **`1.69 ms/帧`**（提速 **364×**），窗口打开 `0 ms`，`.ovw` 全记录读取冷/热 `1.22 ms / 0.15 ms`；
     - **全记录 19.24M 点测量**：由 `178.08 ms`（SSD 全扫 `.bin`）降至 **`9.25 ms`**（提速 **19.2×**，SMB 网络盘优势更显著），三通道 `minimum / maximum` 与原始 `.bin` 全量扫描 100% 比特一致（CH0 `-28531 / 28902`，CH2 `-28501 / 28863`，CH4 `-28255 / 28666`），RMS 误差 `< 0.005%`，`MainWindow` 触发「适应全窗」`0 ms` 同步完成、测量表总计 `377 ms` 收敛；
     - **百万点 HiRes 离线文件回放**：首帧 `16.61 ms`，调理缓存命中后平移 **`11.95 ms/帧`**，光标 **`1.78 ms/帧`**。


## V3.10 更新说明（回归克制工业仪表风格 & 数值调节框高对比度箭头修复）

1. **移除装饰性图标，统一低饱和硬朗工业外观（`MainWindow`, `parameterpanel`, `channel_inspector`, `record_replay_dialog`, `measure_panel`, `connection_settings_dialog`, `waveformwidget`）**
   - 仅保留通道颜色小方块 (`ScopeIcons::colorSwatch`) 以便在 32 路通道列表与回放面板中快速区分通道；全面移除其余按钮、菜单、模式切换栏、工具栏、下拉列表及状态栏上的装饰性彩色图标与过度圆角胶囊效果，并将 `RecordReplayPanel` 路径工具栏恢复为清晰的中文按钮（「设备共享」「浏览...」「刷新」）。
   - 全局视觉收敛为接近 V2 的硬朗工业仪表风格：`#0A0E17 / #121924 / #0D131D` 深色基调、透明/扁平工具栏、`2px` 锐利边框与矩形推子滑块、`QGroupBox` 细线工业框及单一工业青 (`#00D4EE` / `#1B455F`) 主强调色，大幅减少高饱和彩色按钮与多色装饰。

2. **修复数值调节框 (`SpinBox`) 与下拉框 (`ComboBox`) 箭头与背景同色问题（`MainWindow::applyIndustrialTheme`）**
   - 将全局工业主题封装为 `MainWindow::applyIndustrialTheme(QApplication &)`，挂载 `IndustrialScopeStyle` 代理样式并配置完整的深色 `QPalette`；自绘高对比度上下调节三角箭头（可调亮银蓝 `#CFE2F5` / 悬停高亮 `#FFFFFF` / 禁用或只读态 `#506073`）与清晰复选框对勾，同时为 `::up-button` / `::down-button` / `::drop-down` 按钮帽设置与输入框明确区分的金属灰蓝底色与左/中分隔线，确保每个数值框均可一目了然识别与调节。

## V3.11 更新说明（UART / RS-232 / RS-485 / RS-422 串行协议解码）

1. **串行物理层与协议解码引擎（`serial_decoder.{h,cpp}`, `smb_record_reader.{h,cpp}`）**
   - 新增 `SerialBusStreamDecoder` 与 `SerialDecoder`，原生支持 **UART (TTL)**、**RS-232**（默认反相逻辑）、**RS-485**（默认软件差分 `A − B`、施密特迟滞 + 高阻死区持续维持后自动恢复空闲态 + 窄毛刺抑制）及 **RS-422**（`TX±` 与 `RX±` 双总线全双工同步解码并按时间戳归并）。
   - 支持可配置波特率（含常见标准波特率列表、自定义任意波特率及基于最小脉宽/直方图统计的**自动波特率探测**与高低电平**自动阈值/迟滞计算**）、`5..9` 位数据位、`无/偶/奇/Mark/Space` 校验位、`1 / 1.5 / 2` 停止位、`LSB / MSB` 字节序、帧间隙自动分包，以及奇偶校验错、帧错误与 `Break` 检出。
   - 在 `smb_record_reader.{h,cpp}` 新增 `streamSmbRawSegments()` 原始分段流式回调，并实现 `SerialDecoder::decodeSmbRecording()` 对跨分段设备长记录的无损无缝流式解码（支持进度回调与取消令牌）。

2. **波形画布叠加与交互联动（`waveformwidget.{h,cpp}`）**
   - 画布底部内嵌协议总线解码轨：放大细节视窗显示六边形字节气泡（HEX / ASCII / Dec / Bin）、错帧红框标记与高亮选中金框，高密度压缩视窗自动聚合为连续报文块；开启差分与阈值线后可同步叠加绘制 `DIFF CHx−CHy` 差分波形、判决阈值虚线与迟滞带。
   - 支持鼠标悬停显示时间区间与 ASCII/错误详情、点击气泡选中表格对应行、底部协议表点击报文或字节触发 `focusTimeRangeMs()` 自动缩放定位至对应波形起止位置。

3. **工业风工作区集成与预设持久化（`parameterpanel.{h,cpp}`, `protocol_panel.{h,cpp}`, `MainWindow.{h,cpp}`）**
   - 右侧参数栏新增第 4 个「协议」标签页（按所选协议/单端或差分动态显隐通道行，含过采样倍比提示与录波全记录后台解码进度控制）；画布下方由「测量表 | 协议解码」共享紧凑标签页切换（支持按报文/按字节、RS-422 TX/RX 过滤、仅看错帧、Hex/ASCII 搜索跳转及 CSV 导出），工具栏与分析菜单提供「协议解码」开关。
   - 支持将协议解码参数完整保存/载入至工作区设置与 `.wdcfg` 预设，并维持 V3.10 克制工业仪表样式。

## V3.12 更新说明（全面架构瘦身、虚拟化协议表、分级解码缓存、线程池隔离与 64 位升级）

1. **虚拟化 `ProtocolPanel` 与分级协议解码缓存（`protocol_panel.{h,cpp}`, `protocol_decode_controller.{h,cpp}`）**
   - 将协议解码表由 `QTableWidget` 重构为 `QTableView + ProtocolTableModel (QAbstractTableModel)`，消除百万行场景下 `QTableWidgetItem` 内存膨胀与 UI 冻结；固定行高按需渲染并改用 `std::lower_bound` / `std::upper_bound` 实现 `selectFrame()` 对 `100,000+` 帧数据的 O(log N) 二分定位与跳转。
   - 新增 `ProtocolDecodeController` 并接入两级结果缓存：静态捕获/离线文件（`<= 262,144` 点）整段一次解码缓存，`SmbReplayRecording` 全记录后台解码结果钉住缓存；后续平移缩放或切换 `HEX / ASCII / DEC / BIN` 与显示开关均实现 `0 ms` 零重算命中，切波、改参或切换文件自动精准失效。

2. **统一波形数据视图、内存瘦身与死代码清理（`wave_data_view.{h,cpp}`, `waveformmodel.{h,cpp}`, `waveformwidget.cpp`, `scope_icons.{h,cpp}`, `datasource.{h,cpp}`）**
   - 新增 `WaveDataView::extractChannels()` 与 `WaveDataView::extractVisibleDiff()` 统一处理实时流、捕获预览、定长捕获、离线文件与 SMB 长记录 4 套数据源读取逻辑，精简 `WaveformWidget::drawSerialDiffTrace()` 并修复阈值标签与 `T 0.000 V` 触发电平标签右侧重叠问题。
   - `WaveformModel` 支持可选环形缓冲分配（`allocateRings = false`），为仅用于离线/记录回放的 `m_replayModel` 省去 **64 MiB** 无效常驻内存并补齐全工程 `.ring` 空指针防护；显式重置无触发文件加载后的 `captureEndMs = 0.0`。
   - 清理 `scope_icons.{h,cpp}` 未用矢量绘制、`datasource.{h,cpp}` 未使用 `UdpDataSource` 及 `MainWindow` 残留模拟采集成员。

3. **线程池隔离与 `MainWindow` 模块化拆解（`scope_thread_pools.{h,cpp}`, `scope_theme.{h,cpp}`, `device_storage_controller.{h,cpp}`, `workspace_preset_io.{h,cpp}`, `mainwindow_ui.cpp`, `mainwindow_replay_io.cpp`）**
   - 建立 `computePool`、`replayIoPool` 与 `backgroundIoPool` 三套隔离线程池，全工程 `QtConcurrent::run` 按交互计算 / 交互回放 / 慢速 SMB 后台 I/O 严格分池，避免离线扫描或导出阻塞测量与视窗解码。
   - 将原 `5,394` 行 `MainWindow.cpp` 拆解为主题、线程池、统一数据视图、协议控制器、存储控制器、工作区预设 I/O、UI 构建与回放 I/O 独立模块，保留全部公开接口与 V3.10 克制工业仪表外观（含 `QTableView` 统一样式）。
   - 发布产线全面升级至 **64 位 MinGW (`mingw73_64`)** 编译与打包部署，解除 32 位 2 GiB 虚拟地址空间限制。

## V3.13 更新说明（多组光标引擎、物理坐标锚定、XY 李萨如测量与零拷贝跟踪重构）

1. **独立多组光标数据引擎（`scope_cursor.{h,cpp}`, `waveformwidget.{h,cpp}`）**
   - 从像素坐标重构为独立状态模型 `CursorWorkspaceState`：默认开启 `G1`，可通过 `+ / ×` 扩展至最多 **4 组光标 (`G1..G4`)**，每组拥有独立模式（`关 / X / Y / XY / 跟踪`）、`A/B` 独立或同源信号源（支持 `CH0..CH31` 任意已启用通道、`M1`、`REF1`、`REF2`）、`联动 (Link Δ)`（及画布 `Alt` 临时联动）与高区分度配色对。
   - 统一画布宽度分母公式为 `r.width() - 1`，彻底区分 **「锁波形 (`Waveform`)」**（默认物理时间 `tMs`/电压 `volt` 锚定，平移缩放时随波形同步跟随）与 **「锁屏幕 (`Screen`)」**（百分比屏幕比例锁定）两种锚定模式，超界时在画布边缘显示可点击的越界胶囊标签（`◀ A1` / `B1 ▶` / `▲` / `▼`）并支持面板一键「拉回」。

2. **XY 李萨如二维光标、多通道实时探针与特征一键吸附**
   - XY 模式下光标基于 `xyPlotSquare()` 严格绘制与拖拽在方形李萨如区域内，同步解算 `ΔX`、`ΔY`、`ΔY/ΔX` 及极坐标矢量 `(R1, θ1)`、`(R2, θ2)`、`ΔR`、`Δθ`。
   - 重写 `sampleValueAtTimeMs()`：直接按单点邻近 `16` 样点微切片或 `m_mathSeriesCache` 解算跟踪点电压，消除实时流下每秒多次 `262K` 点整块拷贝；数据缺失或跨段空洞严格返回 `NaN`（UI 显示 `--`，杜绝陈旧假值）。
   - 新增「全可见通道探针」（同 X 坐标同步读出所有可见通道点位）及 `Peak/Valley`（峰谷定位）、`Rising 10-90%`、`Falling 90-10%`（单调边沿 10%–90% 自动吸附）。

3. **画布交互体验优化、分屏联动与预设持久化（`parameterpanel.{h,cpp}`, `plotarea.{h,cpp}`, `workspace_preset_io.{h,cpp}`, `MainWindow.{h,cpp}`, `mainwindow_ui.cpp`）**
   - 画布空白区恢复左键平移拖拽，仅点击光标虚线/交叉环 ±8px 热区才拖拽光标；悬浮读数卡片半透明可拖动（含展开/收起「浮卡」开关）并支持 `Tab` 切焦 + 方向键精调（`Shift` 10px，`Alt` 联动）。
   - 支持分屏全局广播、回放切窗与通道开关自动刷新可选信号源与读数，完整持久化 `cursors` 至工作区设置与 `.wdcfg` 预设文件。

4. **硬件单通道差分 RS-422/485 与自动波特率鲁棒性升级（`serial_decoder.cpp`, `parameterpanel.cpp`, `protocol_decode_controller.cpp`）**
   - 适配每通道内置 `+/-` 硬件差分的接入方式：将协议面板「接线方式」选项明确为「**单通道 | 双通道 A−B**」，`RS-485` 与 `RS-422` 预设默认使用单通道硬件差分（`0.0 V` 门限、默认不强制绑定未接入的 `RX` 通道）；未开启双通道软件差分时，支持在单通道下直接解码与自动算阈值/波特率。
   - 重写 `SerialDecoder::estimateBaudRate()`：跳过首边沿前的截断残余电平与尾段不完整脉冲，通过聚类合并 + `1T..9T` 整数倍拍频解释度筛选真实单比特宽，修复存在窄毛刺或截断头脉宽时波特率误翻倍（如 `19200 -> 38400`）的问题。

