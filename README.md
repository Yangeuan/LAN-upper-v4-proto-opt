# 加固型分布式存储示波器 —— 桌面端 (`LAN-upper-v4`)

基于 **Qt 5.14.2 / Qt 6 (C++14/17)** 的跨平台示波器与数据回放桌面软件。采用统一核心架构（`scope_core` + `ScopeDeviceBackend`），同一套代码同时构建 **网络版 (`ScopeNetwork`)** 与 **本机 PCIe 直连版 (`ScopeLocal`)**，兼容 Windows 7 SP1/10/11 (x64) 及 Linux (x86_64/ARM64)。

## 产品形态与核心能力

- **统一双模桌面端 (`ScopeNetwork` / `ScopeLocal`)**：
  - **网络版 (`ScopeNetwork`)**：通过单端口 TCP/UDP (`9000`) 连接 RK3588 下位机，配合 SMB 共享或 **HTTP Range (`:9088`) 免共享直连** 实现高速录盘、实时预览、远程主机遥测（`0x71`）、时间同步、电源控制（`0x72`）、Web 管理、黑匣子、BIST 自检与 OTA 状态协同。
  - **本机直连版 (`ScopeLocal`)**：跨 Windows/Linux 通过 `QLibrary` 动态加载 `WDOSC.dll`/`libWDOSC.so`（WD7104 4 路 125 MS/s）与 `WDDAQ2.dll`/`libWDDAQ2.so`（WD6522 32 路 1 MS/s），支持双卡自动探测与在线切换、WD7104 EPCS 校准与旧版负触发补偿、WD6522 Linux 零拷贝直读及本地异步无损 v2 录盘；无板卡或未安装驱动时自动进入离线分析模式。
- **三大工作模式与多屏布局**：
  - **示波模式**：光学十字 `0.2 div` 细分刻度分划板、**Mask 模板越界合格判定（Pass/Fail + 越界即停 + 违规点锁存高亮）**、连续流 / 定长触发采集、底部通道/触发胶囊原位快设浮层、全量程 **SI 物理单位智能直输**、单/双/四分屏、局部 Zoom、余晖与 X-Y 显示；支持 **全景分析** 与 **双屏独立悬浮 (`DualScreenFloat`)** 布局（副屏平铺协议 / FFT·眼图 / 测量）。
  - **存储模式**：连续录盘、多轮触发录盘（模式 3）、实时预览、磁盘容量（SMB / 本地 `QStorageInfo`）与预计可录时长监控、脱机录盘状态同步。
  - **回放模式**：通用 **NI TDMS 2.0 (`.tdms`)** / **CSV (`.csv`)** 波形直接回放与导出、**一键生成独立 HTML5 / 可打印 PDF 工程测试报告 (`.html`，含可选眼图摘要)**、SMB / HTTP Range (`:9088`) / 本地设备记录目录异步加载与多级极值缩略渲染、多轮触发导航、绝对时间显示、配置预设统一为 **`.json`**（含眼图参数持久化）、截图导出 **`.png`**（底层静默兼容打开历史 `.bin`/`.raw`/`.wdcfg`）。
- **分析、眼图与全 6 总线解码**：14 项自动测量（支持单击测量单元格在波形上原位标出辅助线）、Welford 统计、双通道延时/相位、多组光标、数学通道 M1、FFT 频谱与电源品质分析、**实时/回放眼图分析 (`Ctrl+9`，一阶 PLL CDR + 自动速率估测 / 外部同步时钟 + 差分输入 + 相位对齐六边形模板越界判定)**、全 6 种工业/航电总线（UART/RS-232/485/422、SPI、I²C、CAN 2.0A/B、ARINC 429、MIL-STD-1553B）百 GB 分页 `.wddec` 外存协议解码、高阶应用层语义（Modbus RTU、CAN `.dbc` 物理信号、ARINC 429 BNR 航电工程量、1553B 消息字数与 RT `4~12µs` 响应审计）、奈奎斯特采样率实时护栏、7×24h 协议异常监控抓捕与“命中即停”软触发、连续性丢点自检。

## 目录结构

| 路径 | 说明 |
| --- | --- |
| `CMakeLists.txt` | 主构建入口（支持 Qt5/Qt6、Windows/Linux、同时产出 `ScopeNetwork`、`ScopeLocal` 与 `ctest` 单测） |
| `ScopeDemo.pro` | Qt `qmake` 兼容入口（默认网络版；`CONFIG+=local_pcie` 编译本机直连版） |
| `docs/protocol/` | V3 通信协议权威规范（`.md` / 指令表 `.xlsx` / `.html` 与 WD 存储格式 v2 规范） |
| `src/app/` | 程序入口、`MainWindow` 主控调度、UI 装配、回放导出、工作台预设与线程池 |
| `src/backend/` | 统一设备后端抽象层 `ScopeDeviceBackend` |
| `src/local/` | 本机 PCIe 驱动加载器（`pcie_driver_loader`）、本地 v2 异步写盘器与 `LocalPcieBackend` |
| `src/network/` | 协议帧定义 `frame_def.h`（与下位机/安卓版字节一致）、TCP/UDP 通信、设备发现与采集/存储控制器 |
| `src/core/` | 无锁环形缓冲、32 通道数据模型、定标换算、AVX2/SSE2 SIMD、DSP 测量/FFT、眼图分析引擎（`eye_diagram_engine`）与光标模型 |
| `src/storage/` | SMB / HTTP Range (`:9088`) / 本地 v1/v2 记录异步读取、纯 C++ NI TDMS 2.0 读写（`tdms_writer`/`tdms_reader`）、文件解析与回放浏览器 |
| `src/decode/` | 全 6 总线协议解码引擎、百 GB 分页 `.wddec` 外存存储、应用层协议解包（Modbus/DBC/BNR/1553B 事务）、7×24h 异常监控与软触发工作区 |
| `src/ui/` | 波形画布、分屏容器、顶部快捷栏、眼图停靠窗（`eye_diagram_dock`）、通道/参数/测量/FFT/连接/连续性自检面板与工业深色主题 |
| `tests/` | 自动化单元测试（`eye_diagram_test`、`local_pcie_backend_test`、`protocol_engine_test`、`bus_decoders_test`、`tdms_writer_test`、`wd7104_dual_board_test`） |
| `packaging/` | 源码同步门禁 `check_build_sync.ps1`、双版免安装打包 `build_portable.ps1` 与安装程序脚本 |

## 环境要求

- **Windows**：Qt 5.14.2 (`mingw73_64`) + MinGW 7.3.0 x64 + CMake 3.16+（编译产物目标 Win7 SP1 `0x0601`，零外部 VC++ 运行库依赖）
- **Linux**：GCC/Clang + CMake 3.16+ + Qt 5.14+ 或 Qt 6.2+（`Core Gui Widgets Network Concurrent`）

## 构建、测试与打包

> 若 Windows 源码路径包含中文，建议先通过 `cmd /c mklink /J C:\tmp\scope_src "<绝对路径>"` 映射到纯 ASCII 路径再构建（清理请使用 `cmd /c rmdir C:\tmp\scope_src`）。

### 1. CMake 双版构建与自动化测试（推荐）

```powershell
$env:PATH = "C:\Qt\Qt5.14.2\5.14.2\mingw73_64\bin;C:\Qt\Qt5.14.2\Tools\mingw730_64\bin;C:\Program Files\CMake\bin;$env:PATH"
cmake -S C:\tmp\scope_src -B C:\tmp\scope_bld -G "MinGW Makefiles" `
  -DSCOPE_QT_MAJOR=5 -DCMAKE_PREFIX_PATH="C:\Qt\Qt5.14.2\5.14.2\mingw73_64" -DCMAKE_BUILD_TYPE=Release
cmake --build C:\tmp\scope_bld -j 8

# 校验双构建清单一致并运行 ctest
powershell -ExecutionPolicy Bypass -File packaging\check_build_sync.ps1
$env:QT_QPA_PLATFORM = "offscreen"
ctest --test-dir C:\tmp\scope_bld --output-on-failure
```

### 2. qmake 兼容构建

```powershell
qmake.exe C:\tmp\scope_src\ScopeDemo.pro CONFIG+=release                 # 网络版
qmake.exe C:\tmp\scope_src\ScopeDemo.pro CONFIG+=release CONFIG+=local_pcie  # 本机直连版
mingw32-make.exe -j8 release
```

### 3. 一键构建双版绿色免安装运行包

```powershell
# 同时构建并打包网络版与本机直连版（可选 Network | Local | Both）
powershell -ExecutionPolicy Bypass -File packaging\build_portable.ps1 -Edition Both
```

脚本自动完成 CMake Release 编译、收集 Qt5/MinGW 运行时 DLL 与插件、执行 Win7 SP1 x64 `objdump` 传递依赖与 API 审计；为本机直连版自动生成 `drivers/` 目录及 `驱动部署说明.txt`，并输出绿色免安装目录与 `.zip` 压缩包。

## 本机直连版驱动部署

| 平台 | 高速 4 路 (WD7104) | 低速 32 路 (WD6522) | 默认搜索顺序 |
| --- | --- | --- | --- |
| **Windows x64** | `WDOSC.dll` | `WDDAQ2.dll` | `WD7104_LIB_PATH` / `WD6522_LIB_PATH` → 程序同目录 → `./drivers/` → `PATH` |
| **Linux x64/ARM64** | `libWDOSC.so` | `libWDDAQ2.so` | `WD7104_LIB_PATH` / `WD6522_LIB_PATH` → 程序同目录 → `./drivers/` → `../lib/` → `/usr/local/lib/` → `LD_LIBRARY_PATH` |

## 协议与对接约定

- 通信协议唯一代码定义：`src/network/frame_def.h`（须与下位机 `wd6522_service_c_v3/frame_def.h` 及安卓版 `LAN-upper-android/src/network/frame_def.h` 逐字节一致）。
- 默认通信端口：TCP/UDP `9000`；默认设备 IP：`192.168.0.100`；SMB 共享名：`WD6522_RECORDS`。
- 权威协议规范与指令表见 `docs/protocol/`。
