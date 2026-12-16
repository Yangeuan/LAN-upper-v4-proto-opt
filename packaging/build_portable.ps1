param(
    [ValidateSet("Unified", "Network", "Local", "Both")]
    [string]$Edition = "Unified",
    [string]$QtBaseDir = "",
    [string]$CMakeExe = ""
)

$ErrorActionPreference = 'Stop'

# 自动探测 Qt 5.14.2 (MinGW 7.3.0 x64, Windows 7 SP1 x64 官方最后兼容版本)
$qtCandidates = @()
if ($QtBaseDir) { $qtCandidates += $QtBaseDir }
$qtCandidates += @("E:\Qt\Qt5.14.2", "C:\Qt\Qt5.14.2", "D:\Qt\Qt5.14.2")

$qtRoot = $null
$mgwBin = $null
foreach ($cand in $qtCandidates) {
    $r = Join-Path $cand "5.14.2\mingw73_64"
    $m = Join-Path $cand "Tools\mingw730_64\bin"
    if ((Test-Path (Join-Path $r "bin\qmake.exe")) -and (Test-Path (Join-Path $m "g++.exe"))) {
        $qtRoot = $r
        $mgwBin = $m
        break
    }
}
if (-not $qtRoot) {
    throw "未找到 Qt 5.14.2 MinGW 7.3.0 x64 工具链，请通过 -QtBaseDir 指定根目录（例如 C:\Qt\Qt5.14.2）"
}

# 自动探测 CMake
$cmakePath = $null
if ($CMakeExe -and (Test-Path $CMakeExe)) {
    $cmakePath = $CMakeExe
} else {
    $cmakeCandidates = @(
        "C:\Program Files\CMake\bin\cmake.exe",
        "C:\Qt\Tools\CMake_64\bin\cmake.exe"
    )
    $cmdCmake = Get-Command cmake -ErrorAction SilentlyContinue
    if ($cmdCmake) { $cmakeCandidates += $cmdCmake.Source }
    foreach ($c in $cmakeCandidates) {
        if ($c -and (Test-Path $c)) { $cmakePath = $c; break }
    }
}
if (-not $cmakePath) {
    throw "未找到 cmake.exe，请安装 CMake 或通过 -CMakeExe 指定路径"
}

$qtBin    = "$qtRoot\bin"
$cmakeDir = Split-Path -Parent $cmakePath
$env:PATH = "$qtBin;$mgwBin;$cmakeDir;$env:PATH"

$srcReal   = Split-Path -Parent $PSScriptRoot
$repoRoot  = Split-Path -Parent $srcReal
$dateTag   = Get-Date -Format "yyyyMMdd"

$tmpRoot   = Join-Path $env:TEMP "pdaq_v4_pkg"
$srcJunc   = Join-Path $tmpRoot "src_junc"
$bldApp    = Join-Path $tmpRoot "portable_cmake_bld"
$stageBase = Join-Path $tmpRoot "portable_stage"

$buildNetwork = ($Edition -eq "Unified" -or $Edition -eq "Network" -or $Edition -eq "Both")
$buildLocal   = ($Edition -eq "Local"   -or $Edition -eq "Both")

function Remove-JunctionSafe([string]$path) {
    if (Test-Path $path) {
        $it = Get-Item $path -Force
        if ($it.Attributes -band [IO.FileAttributes]::ReparsePoint) {
            cmd /c rmdir "$path" | Out-Null
        } else {
            throw "Refusing to remove non-junction path: $path"
        }
    }
}

function Invoke-Win7Audit([string]$stageDir, [string]$objdump) {
    $packaged = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)
    Get-ChildItem $stageDir -Filter "*.dll" | ForEach-Object { [void]$packaged.Add($_.Name) }

    # 严格的 Windows 7 SP1 x64 系统内置 DLL 白名单（绝不使用宿主机 Win10/11 System32 掩盖问题）
    $win7InboxDlls = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)
    @(
        "kernel32.dll", "user32.dll", "gdi32.dll", "shell32.dll", "advapi32.dll",
        "ole32.dll", "oleaut32.dll", "uuid.dll", "comdlg32.dll", "comctl32.dll",
        "msvcrt.dll", "ws2_32.dll", "iphlpapi.dll", "netapi32.dll", "mpr.dll",
        "winmm.dll", "imm32.dll", "uxtheme.dll", "dwmapi.dll", "wtsapi32.dll",
        "userenv.dll", "version.dll", "shlwapi.dll", "crypt32.dll", "dnsapi.dll",
        "secur32.dll", "rpcrt4.dll", "setupapi.dll", "winspool.drv", "opengl32.dll",
        "glu32.dll", "netutils.dll", "srvcli.dll", "wkscli.dll", "samcli.dll",
        "bcrypt.dll", "ncrypt.dll", "psapi.dll", "dbghelp.dll", "ntdll.dll",
        "oleacc.dll", "uiautomationcore.dll", "d3d9.dll", "d3d11.dll", "dxgi.dll"
    ) | ForEach-Object { [void]$win7InboxDlls.Add($_) }

    # 禁止直接静态导入的 Win8+/Win10+-only API 列表
    $forbiddenWin8PlusApis = @(
        "GetSystemTimePreciseAsFileTime",
        "SetThreadDescription",
        "GetThreadDescription",
        "DiscardVirtualMemory",
        "OfferVirtualMemory",
        "PrefetchVirtualMemory",
        "CopyFile2",
        "CreateFile2",
        "WaitOnAddress",
        "WakeByAddressSingle",
        "WakeByAddressAll",
        "GetDpiForWindow",
        "GetDpiForSystem",
        "SetProcessDpiAwareness",
        "SetProcessDpiAwarenessContext",
        "CreateIoRing",
        "VirtualAlloc2",
        "GetSystemCpuSetInformation",
        "RoInitialize"
    )

    $missing = @()
    $badApis = @()
    $checked = 0
    $bins = Get-ChildItem $stageDir -Recurse -File | Where-Object { $_.Extension -in ".exe", ".dll" }
    foreach ($bin in $bins) {
        $checked++
        $rel = $bin.FullName.Substring($stageDir.Length + 1)
        $prevEap = $ErrorActionPreference
        $ErrorActionPreference = 'Continue'
        $out = & $objdump -p $bin.FullName 2>&1
        $rc  = $LASTEXITCODE
        $ErrorActionPreference = $prevEap
        if ($rc -ne 0) { throw "objdump failed on $rel (exit=$rc)" }
        $text = ($out -join "`n")

        # 检查 PE Subsystem 版本（主程序必须 <= 6.1，兼容 Win7 SP1）
        if ($bin.Extension -eq ".exe") {
            if ($text -match "MajorSubsystemVersion\s+(\d+)") { $maj = [int]$Matches[1] } else { $maj = 0 }
            if ($text -match "MinorSubsystemVersion\s+(\d+)") { $min = [int]$Matches[1] } else { $min = 0 }
            Write-Host "  PE Subsystem ($rel): $maj.$min (Win7 SP1 requires <= 6.1)"
            if ($maj -gt 6 -or ($maj -eq 6 -and $min -gt 1)) {
                throw "Main executable requires subsystem $maj.$min (> Win7 6.1)!"
            }
        }

        foreach ($m in [regex]::Matches($text, "DLL Name:\s+(\S+)")) {
            $d = $m.Groups[1].Value
            if (-not $packaged.Contains($d) -and -not $win7InboxDlls.Contains($d)) {
                $missing += "$rel -> $d"
            }
        }

        if ($bin.Extension -eq ".exe") {
            foreach ($api in $forbiddenWin8PlusApis) {
                if ($text -match ("\b" + [regex]::Escape($api) + "\b")) {
                    $badApis += "$rel imports Win8+/10+ API: $api"
                }
            }
        }
    }

    if ($missing.Count -gt 0) {
        Write-Host "MISSING/NON-WIN7 DLL DEPS:"
        $missing | ForEach-Object { Write-Host "  $_" }
        throw "Win7 DLL dependency audit failed!"
    }
    if ($badApis.Count -gt 0) {
        Write-Host "FORBIDDEN WIN8+/10+ API IMPORTS:"
        $badApis | ForEach-Object { Write-Host "  $_" }
        throw "Win7 API surface audit failed!"
    }
    Write-Host "WIN7_AUDIT_OK: checked=$checked binaries, 0 non-Win7 DLLs, 0 Win8+/10+ static APIs"
}

function Publish-PortableEdition(
    [string]$editionKey,
    [string]$builtExe,
    [string]$appName,
    [string]$readmeText,
    [bool]$includeDriversDir
) {
    if (-not (Test-Path $builtExe)) {
        throw "未找到已编译产物：$builtExe"
    }

    $stageDir = Join-Path $stageBase $editionKey
    if (Test-Path $stageDir) { Remove-Item $stageDir -Recurse -Force }
    New-Item -ItemType Directory -Path $stageDir -Force | Out-Null

    $vi = (Get-Item $builtExe).VersionInfo
    Write-Host "=== [$editionKey] Stage Win7/10/11 x64 Portable Runtime Bundle ==="
    Write-Host "VersionInfo: Product=$($vi.ProductName) | Desc=$($vi.FileDescription) | Co=$($vi.CompanyName) | Ver=$($vi.FileVersion)"

    foreach ($dll in @("Qt5Core.dll", "Qt5Gui.dll", "Qt5Widgets.dll", "Qt5Network.dll", "Qt5Concurrent.dll")) {
        Copy-Item "$qtBin\$dll" $stageDir -Force
    }
    foreach ($dll in @("libgcc_s_seh-1.dll", "libstdc++-6.dll", "libwinpthread-1.dll")) {
        $srcDll = Join-Path $qtBin $dll
        if (-not (Test-Path $srcDll)) { $srcDll = Join-Path $mgwBin $dll }
        Copy-Item $srcDll $stageDir -Force
    }

    New-Item -ItemType Directory -Path "$stageDir\platforms","$stageDir\styles","$stageDir\imageformats","$stageDir\bearer","$stageDir\translations" -Force | Out-Null
    Copy-Item "$qtRoot\plugins\platforms\qwindows.dll" "$stageDir\platforms\qwindows.dll" -Force
    Copy-Item "$qtRoot\plugins\styles\qwindowsvistastyle.dll" "$stageDir\styles\qwindowsvistastyle.dll" -Force
    foreach ($imgDll in @("qico.dll", "qjpeg.dll", "qgif.dll", "qwbmp.dll")) {
        $p = "$qtRoot\plugins\imageformats\$imgDll"
        if (Test-Path $p) { Copy-Item $p "$stageDir\imageformats\$imgDll" -Force }
    }
    if (Test-Path "$qtRoot\plugins\bearer\qgenericbearer.dll") {
        Copy-Item "$qtRoot\plugins\bearer\qgenericbearer.dll" "$stageDir\bearer\qgenericbearer.dll" -Force
    }
    Copy-Item "$qtRoot\translations\qt_zh_CN.qm" "$stageDir\translations\qt_zh_CN.qm" -Force
    Set-Content -Path "$stageDir\qt.conf" -Value "[Paths]`r`nPlugins=.`r`nTranslations=translations`r`n" -Encoding ASCII

    $mainExe = Join-Path $stageDir "${appName}.exe"
    Copy-Item $builtExe $mainExe -Force

    [System.IO.File]::WriteAllText(
        (Join-Path $stageDir "使用说明.txt"),
        $readmeText,
        (New-Object System.Text.UTF8Encoding($true))
    )

    if ($includeDriversDir) {
        $driversDir = Join-Path $stageDir "drivers"
        New-Item -ItemType Directory -Path $driversDir -Force | Out-Null
        $driverGuide = @"
====================================================================
  本机直连版 PCIe 采集卡 64 位驱动库部署说明 (drivers/)
====================================================================

一、放置位置与所需文件（必须为 64 位 x64 动态库）
  请根据本机所插采集卡型号，将对应原厂/修复版 64 位驱动 DLL 放入本目录（drivers\）：
  1. 高速 4 路板卡（WD7104，125 MS/s）：
     - 放置文件：WDOSC.dll（推荐 V1.01 64 位修复版，勿与旧版 32 位或无扇区4旧DLL混用）
  2. 低速 32 路板卡（WD6522 / WD6530，1 MS/s）：
     - 放置文件：WDDAQ2.dll（64 位版本）

  若本机同时插有两张板卡，可同时放入 WDOSC.dll 与 WDDAQ2.dll，软件启动后会自动探测双卡并在界面提供切换入口。

二、运行时驱动搜索优先级
  1. 环境变量：WD7104_LIB_PATH / WD6522_LIB_PATH（可指定完整 DLL 路径）
  2. 程序同目录（与主程序 .exe 同级）
  3. 本目录（.\drivers\）
  4. 系统 PATH 目录

三、无硬件板卡时的行为
  - 若未安装驱动 DLL 或本机未插采集卡，程序仍可正常启动并自动进入离线分析模式：
    支持打开历史 WD v1/v2 录盘目录、执行百 GB 分页协议解码（.wddec）、波形测量、FFT 与 TDMS/CSV 导出。

四、常见问题排查
  - 提示「缺少必需导出符号」或加载失败：请确认放入的是 64 位（x64）DLL，且已安装对应的 PCIe 内核驱动（设备管理器中无感叹号）。
  - WD7104 负触发或后 5 档零点偏差：请确认已使用修复版 V1.01 WDOSC.dll，且板卡 EPCS 校准扇区格式与驱动一致。
"@
        [System.IO.File]::WriteAllText(
            (Join-Path $driversDir "驱动部署说明.txt"),
            $driverGuide,
            (New-Object System.Text.UTF8Encoding($true))
        )
    }

    Write-Host "=== [$editionKey] Audit Transitive DLL Dependencies & Win7 SP1 x64 API Surface ==="
    Invoke-Win7Audit -stageDir $stageDir -objdump "$mgwBin\objdump.exe"

    $outRoot  = Join-Path $repoRoot "outputs\$appName"
    $portable = Join-Path $outRoot  "${appName}_绿色免安装版"
    $zipOut   = Join-Path $outRoot  "${appName}_绿色免安装版_${dateTag}.zip"

    Write-Host "=== [$editionKey] Publish Portable Folder & ZIP Archive ==="
    New-Item -ItemType Directory -Path $outRoot -Force | Out-Null

    # 清理同版本旧日期 zip，保持 outputs/ 整洁无历史重复压缩包
    Get-ChildItem $outRoot -Filter "${appName}_绿色免安装版_*.zip" -File -ErrorAction SilentlyContinue |
        Remove-Item -Force -ErrorAction SilentlyContinue

    if (Test-Path $portable) { Remove-Item $portable -Recurse -Force }
    Copy-Item $stageDir $portable -Recurse -Force

    Add-Type -AssemblyName System.IO.Compression
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $topName = Split-Path -Leaf $portable
    $fileCount = 0
    $rawBytes = [int64]0
    $zip = [System.IO.Compression.ZipFile]::Open($zipOut, [System.IO.Compression.ZipArchiveMode]::Create)
    try {
        Get-ChildItem $portable -Recurse -File | Sort-Object FullName | ForEach-Object {
            $rel = $_.FullName.Substring($portable.Length + 1).Replace('\', '/')
            $entryName = "$topName/$rel"
            [System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile(
                $zip, $_.FullName, $entryName, [System.IO.Compression.CompressionLevel]::Optimal) | Out-Null
            $fileCount++
            $rawBytes += $_.Length
        }
    } finally {
        $zip.Dispose()
    }
    $zipSize = (Get-Item $zipOut).Length
    $sha = (Get-FileHash $zipOut -Algorithm SHA256).Hash
    Write-Host ("ZIP_OK [$editionKey]: files={0} raw={1:N2}MB zip={2:N2}MB" -f $fileCount, ($rawBytes / 1MB), ($zipSize / 1MB))
    Write-Host "Folder : $portable"
    Write-Host "ZIP    : $zipOut"
    Write-Host "SHA256 : $sha"
}

try {
    New-Item -ItemType Directory -Path $tmpRoot -Force | Out-Null
    Remove-JunctionSafe $srcJunc
    foreach ($d in @($bldApp, $stageBase)) {
        if (Test-Path $d) { Remove-Item $d -Recurse -Force }
        New-Item -ItemType Directory -Path $d -Force | Out-Null
    }
    cmd /c mklink /J "$srcJunc" "$srcReal" | Out-Null

    Write-Host "=== [1/2] Clean CMake Release Build (Edition=$Edition, Qt 5.14.2 MinGW64, Win7 Target 0x0601) ==="
    Write-Host "QtRoot : $qtRoot"
    Write-Host "MinGW  : $mgwBin"
    Write-Host "CMake  : $cmakePath"

    $cmakeArgs = @(
        "-S", $srcJunc,
        "-B", $bldApp,
        "-G", "MinGW Makefiles",
        "-DCMAKE_BUILD_TYPE=Release",
        "-DSCOPE_QT_MAJOR=5",
        "-DCMAKE_PREFIX_PATH=$qtRoot",
        "-DSCOPE_BUILD_NETWORK=$(if ($buildNetwork) { 'ON' } else { 'OFF' })",
        "-DSCOPE_BUILD_LOCAL=$(if ($buildLocal) { 'ON' } else { 'OFF' })",
        "-DSCOPE_BUILD_TESTS=OFF"
    )

    $ErrorActionPreference = 'Continue'
    $cfgOut = & $cmakePath @cmakeArgs 2>&1
    $cfgRc  = $LASTEXITCODE
    $ErrorActionPreference = 'Stop'
    $cfgOut | ForEach-Object { Write-Host $_ }
    if ($cfgRc -ne 0) { throw "CMake configure failed (exit=$cfgRc)" }

    $targets = @()
    if ($buildNetwork) { $targets += "ScopeNetwork" }
    if ($buildLocal)   { $targets += "ScopeLocal" }

    $buildArgs = @("--build", $bldApp, "-j", "8", "--target") + $targets
    $ErrorActionPreference = 'Continue'
    $bldOut = & $cmakePath @buildArgs 2>&1
    $bldRc  = $LASTEXITCODE
    $ErrorActionPreference = 'Stop'

    $bldWarns = @($bldOut | Where-Object { $_ -match 'warning:' })
    Write-Host "Build exit=$bldRc warnings=$($bldWarns.Count)"
    if ($bldWarns.Count -gt 0) { $bldWarns | Select-Object -First 20 | ForEach-Object { Write-Host $_ } }
    if ($bldRc -ne 0) {
        $bldOut | Select-Object -Last 40 | ForEach-Object { Write-Host $_ }
        throw "CMake Release build failed (exit=$bldRc)"
    }

    Write-Host "=== [2/2] Package Requested Edition(s): $Edition ==="

    if ($buildNetwork) {
        $netReadme = @"
====================================================================
  加固型分布式存储示波器 - 统一双模绿色免安装版 (Win7 SP1 / 10 / 11 x64)
====================================================================

一、运行环境与统一双模说明
  - 操作系统：Windows 7 SP1 (64位) / Windows 10 (64位) / Windows 11 (64位)
  - 无需安装任何运行库，解压后直接双击「加固型分布式存储示波器.exe」即可启动。
  - 同一程序内置两种接入模式，可在顶部菜单「设备 -> 接入模式」随时一键切换（也支持 --local / --network 启动参数）：
    1) 远程下位机 (TCP/IP)：通过网口（TCP/UDP 9000）连接 RK3588 下位机；
    2) 本机 PCIe 采集卡直连：将 64 位驱动库（WDOSC.dll / WDDAQ2.dll）放入同级 drivers\ 目录即可零网络直采（详见 drivers\驱动部署说明.txt）。
  - 支持直接将 .tdms / .csv / .json 预设或录盘目录拖入窗口打开。

二、本版核心功能与优化
  1. 双板卡自动识别与 V3 通信协议：
     - 支持通过千兆网（TCP/UDP 9000）连接 RK3588 下位机，自动兼容 WD6522（32 路 1 MS/s）与 WD7104（4 路 125 MS/s）双采集卡，支持远程主机遥测、时间同步与电源控制。
  2. 百 GB 级零 OOM 外存分页协议解析与缓存秒开（.wddec）：
     - 协议解析结果采用定长紧凑二进制分页持久化，常驻内存严格封顶，支持十亿级帧/事务流式边解边看，再次打开自动复用历史 .wddec 缓存。
  3. 概览侧车（.ovw）稀疏剪枝与多核并发：
     - 预扫 .ovw 概览自动跳过空闲段与空闲块，长时突发通信记录提速显著；支持完整 CSV / 仅错误 CSV / TXT 诊断报告导出。
  4. 示波模式 7x24h 协议异常连续监控抓捕：
     - 正常流量零落盘、O(1) 恒定内存运行；命中异常自动无损截取前后波形保存为标准 v2 记录目录并支持一键回放。
"@
        $netExe = Join-Path $bldApp "ScopeNetwork.exe"
        Publish-PortableEdition `
            -editionKey $(if ($Edition -eq "Unified") { "Unified" } else { "Network" }) `
            -builtExe $netExe `
            -appName "加固型分布式存储示波器" `
            -readmeText $netReadme `
            -includeDriversDir $true

        $localRelDir = Join-Path $srcReal "release"
        if (-not (Test-Path $localRelDir)) { New-Item -ItemType Directory -Path $localRelDir -Force | Out-Null }
        $localRelExe = Join-Path $localRelDir "ScopeDemo.exe"
        try {
            Copy-Item $netExe $localRelExe -Force -ErrorAction Stop
        } catch {
            Write-Host "Note: skipped updating $localRelExe (file in use)"
        }
    }

    if ($buildLocal) {
        $localReadme = @"
====================================================================
  加固型存储示波器（本机直连版） - 绿色免安装版 (Windows 7 SP1 / 10 / 11 x64)
====================================================================

一、运行环境要求
  - 操作系统：Windows 7 SP1 (64位) / Windows 10 (64位) / Windows 11 (64位)
  - 无需安装 Qt 或 VC++ 运行库，解压后直接双击「加固型存储示波器_本机直连版.exe」即可启动。

二、本地 PCIe 驱动配置
  - 请先安装板卡内核驱动，再将 64 位驱动动态库放入本程序同级目录的 drivers\ 文件夹中：
    • 高速 4 路（WD7104）：drivers\WDOSC.dll
    • 低速 32 路（WD6522）：drivers\WDDAQ2.dll
  - 详细部署步骤与排查说明请查阅 drivers\驱动部署说明.txt。
  - 若本机未插采集卡或未放驱动库，程序将自动进入离线分析模式（支持打开历史 v1/v2 记录、波形测量、FFT 与协议解码）。

三、核心能力（与网络版共享桌面核心引擎）
  1. 零网络序列化本地 PCIe 直采与双卡自动探测（WD7104 4 路 / WD6522 32 路）。
  2. 本地磁盘直接异步写入标准 WD 存储格式 v2（含 .ovw 概览侧车与多轮触发回放），与网络版/安卓版数据 100% 互通。
  3. 完整支持百 GB 级分页协议解码（.wddec）、7x24h 协议异常抓捕、14 项波形测量、FFT 频谱与 TDMS/CSV 导出。
"@
        $localExe = Join-Path $bldApp "ScopeLocal.exe"
        Publish-PortableEdition `
            -editionKey "Local" `
            -builtExe $localExe `
            -appName "加固型存储示波器_本机直连版" `
            -readmeText $localReadme `
            -includeDriversDir $true
    }

    Write-Host "=== Portable Package Complete (Edition=$Edition) ==="
} finally {
    Remove-JunctionSafe $srcJunc
    foreach ($d in @($bldApp, $stageBase)) {
        if (Test-Path $d) { Remove-Item $d -Recurse -Force -ErrorAction SilentlyContinue }
    }
}
