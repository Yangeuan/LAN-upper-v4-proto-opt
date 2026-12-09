param(
    [string]$QtBaseDir = ""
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
    throw "未找到 Qt 5.14.2 MinGW 7.3.0 x64 工具链，请通过 -QtBaseDir 指定根目录（例如 E:\Qt\Qt5.14.2）"
}

$qtBin    = "$qtRoot\bin"
$env:PATH = "$qtBin;$mgwBin;$env:PATH"

$appName   = "加固型分布式存储示波器"
$srcReal   = Split-Path -Parent $PSScriptRoot
$repoRoot  = Split-Path -Parent $srcReal
$outRoot   = Join-Path $repoRoot "outputs\$appName"
$portable  = Join-Path $outRoot  "${appName}_绿色免安装版"
$dateTag   = Get-Date -Format "yyyyMMdd"
$zipOut    = Join-Path $outRoot  "${appName}_绿色免安装版_${dateTag}.zip"

$tmpRoot   = Join-Path $env:TEMP "pdaq_v4_pkg"
$srcJunc   = Join-Path $tmpRoot "src_junc"
$bldApp    = Join-Path $tmpRoot "portable_bld"
$stageDir  = Join-Path $tmpRoot "portable_stage"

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

try {
    New-Item -ItemType Directory -Path $tmpRoot -Force | Out-Null
    Remove-JunctionSafe $srcJunc
    foreach ($d in @($bldApp, $stageDir)) {
        if (Test-Path $d) { Remove-Item $d -Recurse -Force }
        New-Item -ItemType Directory -Path $d -Force | Out-Null
    }
    cmd /c mklink /J "$srcJunc" "$srcReal" | Out-Null

    Write-Host "=== [1/4] Clean Release Build ($appName, Qt 5.14.2 MinGW64, Win7 Target 0x0601) ==="
    Write-Host "QtRoot : $qtRoot"
    Write-Host "MinGW  : $mgwBin"
    Push-Location $bldApp
    $ErrorActionPreference = 'Continue'
    & "$qtBin\qmake.exe" "$srcJunc\ScopeDemo.pro" CONFIG+=release 2>&1 | Out-Host
    if ($LASTEXITCODE -ne 0) { Pop-Location; throw "qmake failed" }
    $appOut = & "$mgwBin\mingw32-make.exe" -j8 2>&1
    $appRc  = $LASTEXITCODE
    Pop-Location
    $ErrorActionPreference = 'Stop'
    $appWarns = $appOut | Where-Object { $_ -match 'warning:' }
    Write-Host "Build exit=$appRc warnings=$($appWarns.Count)"
    if ($appWarns.Count -gt 0) { $appWarns | Select-Object -First 20 | ForEach-Object { Write-Host $_ } }
    if ($appRc -ne 0) { $appOut | Select-Object -Last 40 | ForEach-Object { Write-Host $_ }; throw "Release build failed" }

    $builtAppExe = "$bldApp\release\ScopeDemo.exe"
    $vi = (Get-Item $builtAppExe).VersionInfo
    Write-Host "VersionInfo: Product=$($vi.ProductName) | Desc=$($vi.FileDescription) | Co=$($vi.CompanyName) | Ver=$($vi.FileVersion)"

    Write-Host "=== [2/4] Stage Win7/10/11 x64 Portable Runtime Bundle ==="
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
    Copy-Item $builtAppExe $mainExe -Force

    # 写入免安装版使用说明（纯白标）
    $readmeText = @"
====================================================================
  加固型分布式存储示波器 - 绿色免安装版 (Windows 7 SP1 / 10 / 11 x64)
====================================================================

一、运行环境要求
  - 操作系统：Windows 7 SP1 (64位) / Windows 10 (64位) / Windows 11 (64位)
  - 无需安装任何运行库，解压后直接双击「加固型分布式存储示波器.exe」即可启动。
  - 若在老旧 Windows 7 机器上使用，请确认已安装 Windows 7 SP1（无须额外安装 VC++ 运行库）。

二、本版核心优化（超大记录协议后台解析引擎 + 示波异常监控抓捕）
  1. 百 GB 级零 OOM 外存分页存储与历史缓存自动秒开（.wddec）：
     - 协议解析结果采用定长紧凑二进制分页持久化，常驻内存严格封顶（~4~64 MB），
       彻底突破 2 GB 内存上限，支持十亿级帧/事务流式边解边看。
     - 解析过的记录再次打开时会自动检测并秒级复用历史 .wddec 缓存（无需重复全盘扫描，
       兼容未生成 record.end 的记录）；如需重新扫描，点击「重解」即可覆盖刷新缓存。
  2. 概览侧车（.ovw）稀疏空闲段 0 字节剪枝与多核并发：
     - 预扫 .ovw 概览文件自动跳过空闲段与空闲块，长时突发通信记录提速 15x~60x+；
       本地高速盘自动多核无损分片并行，网络共享回放采用 Win7 原生异步双缓冲。
  3. 完整结果导出（CSV / 仅错误 / 诊断报告 TXT）：
     - 在协议结果表格工具栏或停靠窗中点击「导出结果」，支持：
       ① 导出全部结果 (CSV)
       ② 导出当前筛选结果 (CSV)
       ③ 仅导出错误记录 (CSV，基于 64 块错误位图跳过正常段，百 GB 记录极速导出)
       ④ 导出协议诊断报告 (TXT，UTF-8 BOM + CRLF，适配 Win7 记事本直接查阅)
  4. 示波模式 7x24h 协议异常连续监控抓捕（无需全程录盘）：
     - 在实时示波模式打开「协议解码」停靠窗，底部提供「示波异常监控抓捕」面板：
       • 正常流量零落盘、O(1) 恒定内存持续运行；
       • 支持按串口（校验错 / 帧格式错 / BREAK）、SPI（残缺字 / 时钟毛刺）或自定义 HEX 特征触发；
       • 命中异常时自动无损截取「异常前 + 异常后」波形片段，后台异步保存为标准 v2 记录目录
         （含 record.json / seg.bin / seg.ovw / record.end / decoded_snippet.csv / error_event.json）
         并追加记录至总目录 error_monitor_log.csv；
       • 双击事件列表或点击「回放选中」即可一键跳转回放页，T=0 自动锚定异常时刻；
       • 内置冷却去重与段数/磁盘配额保护，并提供「模拟测试」按钮（无下位机时即可一键自测全链路）。
"@
    [System.IO.File]::WriteAllText((Join-Path $stageDir "使用说明.txt"), $readmeText, (New-Object System.Text.UTF8Encoding($true)))

    Write-Host "=== [3/4] Audit Transitive DLL Dependencies & Win7 SP1 x64 API Surface ==="
    $objdump = "$mgwBin\objdump.exe"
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
        $out = & $objdump -p $bin.FullName 2>&1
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

    Write-Host "=== [4/4] Publish Portable Folder & ZIP Archive ==="
    New-Item -ItemType Directory -Path $outRoot -Force | Out-Null
    if (Test-Path $portable) { Remove-Item $portable -Recurse -Force }
    Copy-Item $stageDir $portable -Recurse -Force

    if (Test-Path $zipOut) { Remove-Item $zipOut -Force }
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
    Write-Host ("ZIP_OK: files={0} raw={1:N2}MB zip={2:N2}MB" -f $fileCount, ($rawBytes / 1MB), ($zipSize / 1MB))

    $localRelDir = Join-Path $srcReal "release"
    if (-not (Test-Path $localRelDir)) { New-Item -ItemType Directory -Path $localRelDir -Force | Out-Null }
    $localRelExe = Join-Path $localRelDir "ScopeDemo.exe"
    try {
        Copy-Item $builtAppExe $localRelExe -Force -ErrorAction Stop
    } catch {
        Write-Host "Note: skipped updating $localRelExe (file in use)"
    }

    $sha = (Get-FileHash $zipOut -Algorithm SHA256).Hash
    Write-Host "=== Portable Package Complete ==="
    Write-Host "Folder : $portable"
    Write-Host "ZIP    : $zipOut"
    Write-Host "SHA256 : $sha"
} finally {
    Remove-JunctionSafe $srcJunc
    foreach ($d in @($bldApp, $stageDir)) {
        if (Test-Path $d) { Remove-Item $d -Recurse -Force -ErrorAction SilentlyContinue }
    }
}
