$ErrorActionPreference = 'Stop'

$qtRoot   = "C:\Qt\Qt5.14.2\5.14.2\mingw73_64"
$qtBin    = "$qtRoot\bin"
$mgwBin   = "C:\Qt\Qt5.14.2\Tools\mingw730_64\bin"
$zlibSrc  = "C:\Qt\Qt5.14.2\5.14.2\Src\qtbase\src\3rdparty\zlib\src"
$env:PATH = "$qtBin;$mgwBin;$env:PATH"

$srcReal   = Split-Path -Parent $PSScriptRoot
$repoRoot  = Split-Path -Parent $srcReal
$outRoot   = Join-Path $repoRoot "outputs\便携数据采集分析仪"
$portable  = Join-Path $outRoot  "便携数据采集分析仪_绿色免安装版"
$setupOut  = Join-Path $outRoot  "便携数据采集分析仪_安装包.exe"

$srcJunc   = "C:\tmp\pdaq_v4_src"
$bldApp    = "C:\tmp\pdaq_v4_app_bld"
$bldPkg    = "C:\tmp\pdaq_v4_pkg_bld"
$stageDir  = "C:\tmp\pdaq_v4_stage"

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
    New-Item -ItemType Directory -Path "C:\tmp" -Force | Out-Null
    Remove-JunctionSafe $srcJunc
    foreach ($d in @($bldApp, $bldPkg, $stageDir)) {
        if (Test-Path $d) { Remove-Item $d -Recurse -Force }
        New-Item -ItemType Directory -Path $d -Force | Out-Null
    }
    cmd /c mklink /J "$srcJunc" "$srcReal" | Out-Null

    Write-Host "=== [1/5] Build LAN-upper-v4 Release (Qt 5.14.2 MinGW64) ==="
    Push-Location $bldApp
    $ErrorActionPreference = 'Continue'
    & "$qtBin\qmake.exe" "$srcJunc\ScopeDemo.pro" CONFIG+=release 2>&1 | Out-Host
    if ($LASTEXITCODE -ne 0) { Pop-Location; throw "qmake failed" }
    $appOut = & "$mgwBin\mingw32-make.exe" -j8 2>&1
    $appRc  = $LASTEXITCODE
    Pop-Location
    $ErrorActionPreference = 'Stop'
    $appWarns = $appOut | Where-Object { $_ -match 'warning:' }
    Write-Host "App build exit=$appRc warnings=$($appWarns.Count)"
    if ($appWarns.Count -gt 0) { $appWarns | Select-Object -First 20 | ForEach-Object { Write-Host $_ } }
    if ($appRc -ne 0) { $appOut | Select-Object -Last 40 | ForEach-Object { Write-Host $_ }; throw "App build failed" }

    $builtAppExe = "$bldApp\release\ScopeDemo.exe"
    $vi = (Get-Item $builtAppExe).VersionInfo
    Write-Host "App VersionInfo: Product=$($vi.ProductName) | Desc=$($vi.FileDescription) | Co=$($vi.CompanyName) | Ver=$($vi.FileVersion)"

    Write-Host "=== [2/5] Compile native Win7 Uninstaller & Installer stub (static, 0 external DLLs) ==="
    Push-Location $bldPkg
    # Compile resources
    & "$mgwBin\windres.exe" -I "$srcJunc\packaging" -I "$srcJunc" "$srcJunc\packaging\installer.rc" -O coff -o "$bldPkg\installer_res.o"
    if ($LASTEXITCODE -ne 0) { throw "windres installer.rc failed" }
    & "$mgwBin\windres.exe" -I "$srcJunc\packaging" -I "$srcJunc" "$srcJunc\packaging\uninstaller.rc" -O coff -o "$bldPkg\uninstaller_res.o"
    if ($LASTEXITCODE -ne 0) { throw "windres uninstaller.rc failed" }

    # Compile minimal official Qt5 zlib (inflate + uncompress + crc32) as pure static C
    $zShimDir = "$bldPkg\zshim"
    New-Item -ItemType Directory -Path $zShimDir -Force | Out-Null
    Set-Content -Path "$zShimDir\qglobal.h" -Value "#define Q_CORE_EXPORT extern`r`n" -Encoding ASCII
    $zlibObjs = @()
    foreach ($cfile in @("adler32.c","crc32.c","inffast.c","inflate.c","inftrees.c","uncompr.c","zutil.c")) {
        $obj = "$bldPkg\$($cfile -replace '\.c$','.o')"
        & "$mgwBin\gcc.exe" -O2 -DQT_BOOTSTRAPPED -I "$zShimDir" -I "$zlibSrc" -c "$zlibSrc\$cfile" -o $obj
        if ($LASTEXITCODE -ne 0) { throw "Failed to compile $cfile" }
        $zlibObjs += $obj
    }

    # Build Uninstaller (static Win32 GUI, Subsystem 5.2)
    $uninstExe = "$bldPkg\uninstaller.exe"
    & "$mgwBin\g++.exe" -std=c++14 -O2 -Wall -Wextra -mwindows -municode `
        -static -static-libgcc -static-libstdc++ `
        -I "$srcJunc\packaging" `
        "$srcJunc\packaging\uninstaller.cpp" "$bldPkg\uninstaller_res.o" `
        -lshell32 -lole32 -luuid -lshlwapi -ladvapi32 -lcomctl32 `
        -o $uninstExe
    if ($LASTEXITCODE -ne 0) { throw "Failed to build uninstaller.exe" }

    # Build Installer stub (static Win32 GUI + zlib, Subsystem 5.2)
    $instStub = "$bldPkg\installer_stub.exe"
    & "$mgwBin\g++.exe" -std=c++14 -O2 -Wall -Wextra -mwindows -municode `
        -static -static-libgcc -static-libstdc++ `
        -I "$srcJunc\packaging" -I "$zShimDir" -I "$zlibSrc" `
        "$srcJunc\packaging\installer.cpp" "$bldPkg\installer_res.o" @zlibObjs `
        -lshell32 -lole32 -luuid -lshlwapi -ladvapi32 -lcomctl32 -lgdi32 -luser32 `
        -o $instStub
    if ($LASTEXITCODE -ne 0) { throw "Failed to build installer_stub.exe" }
    Pop-Location

    Write-Host "=== [3/5] Stage clean Win7 x64 runtime bundle ==="
    # Copy exact Win7-compatible Qt 5.14.2 MinGW64 DLLs (Subsystem 5.2, msvcrt-based, zero UCRT/VC++ needed)
    foreach ($dll in @("Qt5Core.dll", "Qt5Gui.dll", "Qt5Widgets.dll", "Qt5Network.dll", "Qt5Concurrent.dll")) {
        Copy-Item "$qtBin\$dll" $stageDir -Force
    }
    foreach ($dll in @("libgcc_s_seh-1.dll", "libstdc++-6.dll", "libwinpthread-1.dll")) {
        Copy-Item "$mgwBin\$dll" $stageDir -Force
    }

    # Copy required Qt plugins
    New-Item -ItemType Directory -Path "$stageDir\platforms","$stageDir\styles","$stageDir\imageformats","$stageDir\translations" -Force | Out-Null
    Copy-Item "$qtRoot\plugins\platforms\qwindows.dll" "$stageDir\platforms\qwindows.dll" -Force
    Copy-Item "$qtRoot\plugins\styles\qwindowsvistastyle.dll" "$stageDir\styles\qwindowsvistastyle.dll" -Force
    foreach ($imgDll in @("qico.dll", "qjpeg.dll", "qgif.dll")) {
        $p = "$qtRoot\plugins\imageformats\$imgDll"
        if (Test-Path $p) { Copy-Item $p "$stageDir\imageformats\$imgDll" -Force }
    }
    if (Test-Path "$qtRoot\plugins\bearer\qgenericbearer.dll") {
        New-Item -ItemType Directory -Path "$stageDir\bearer" -Force | Out-Null
        Copy-Item "$qtRoot\plugins\bearer\qgenericbearer.dll" "$stageDir\bearer\qgenericbearer.dll" -Force
    }

    # Copy Chinese Qt system translations so Open/Save/Yes/No dialogs are Chinese on Win7
    Copy-Item "$qtRoot\translations\qt_zh_CN.qm" "$stageDir\translations\qt_zh_CN.qm" -Force

    # Write clean qt.conf
    Set-Content -Path "$stageDir\qt.conf" -Value "[Paths]`r`nPlugins=.`r`nTranslations=translations`r`n" -Encoding ASCII

    # Copy main executable as 便携数据采集分析仪.exe
    $mainChineseExe = Join-Path $stageDir "便携数据采集分析仪.exe"
    Copy-Item $builtAppExe $mainChineseExe -Force

    # Copy clean portable edition before adding uninstaller.exe
    New-Item -ItemType Directory -Path $outRoot -Force | Out-Null
    if (Test-Path $portable) { Remove-Item $portable -Recurse -Force }
    Copy-Item $stageDir $portable -Recurse -Force

    # Add uninstaller for the installable package payload
    Copy-Item $uninstExe (Join-Path $stageDir "卸载便携数据采集分析仪.exe") -Force

    Write-Host "=== [4/5] Pack single-file Win7 Installer ==="
    @'
import os, struct, sys, zlib

stub_path, stage_dir, out_exe = sys.argv[1], sys.argv[2], sys.argv[3]
with open(stub_path, "rb") as f:
    stub_bytes = f.read()

files = []
for root, _, names in os.walk(stage_dir):
    for name in sorted(names):
        full = os.path.join(root, name)
        rel = os.path.relpath(full, stage_dir).replace("\\", "/")
        files.append((rel, full))
files.sort(key=lambda x: x[0])

payload_offset = len(stub_bytes)
total_uncomp = 0
with open(out_exe, "wb") as out:
    out.write(stub_bytes)
    for rel, full in files:
        with open(full, "rb") as rf:
            raw = rf.read()
        comp = zlib.compress(raw, 9)
        crc = zlib.crc32(raw) & 0xFFFFFFFF
        rel_b = rel.encode("utf-8")
        out.write(struct.pack("<IIII", len(rel_b), len(raw), len(comp), crc))
        out.write(rel_b)
        out.write(comp)
        total_uncomp += len(raw)
    out.write(struct.pack("<8sQIIQ", b"PDAQPKG1", payload_offset, len(files), 0, total_uncomp))

out_size = os.path.getsize(out_exe)
print(f"PACK_OK: files={len(files)} raw={total_uncomp/1048576:.2f}MB installer={out_size/1048576:.2f}MB")
'@ | python - $instStub $stageDir $setupOut
    if ($LASTEXITCODE -ne 0) { throw "Packing installer payload failed" }

    Write-Host "=== [5/5] Sync updated ScopeDemo.exe to outputs\LAN-upper-v4 ==="
    $legacyDir = Join-Path $repoRoot "outputs\LAN-upper-v4"
    $legacyExe = Join-Path $legacyDir "ScopeDemo.exe"
    if (Test-Path $legacyDir) {
        try {
            Copy-Item $builtAppExe $legacyExe -Force -ErrorAction Stop
        } catch {
            $ts = Get-Date -Format "yyyyMMdd_HHmmss"
            Move-Item $legacyExe (Join-Path $legacyDir "ScopeDemo.exe.old_$ts") -Force
            Copy-Item $builtAppExe $legacyExe -Force
        }
        # Also ensure translations\qt_zh_CN.qm exists in legacy output folder
        New-Item -ItemType Directory -Path "$legacyDir\translations" -Force | Out-Null
        Copy-Item "$qtRoot\translations\qt_zh_CN.qm" "$legacyDir\translations\qt_zh_CN.qm" -Force
    }

    Write-Host "=== Build Complete ==="
    Get-Item $setupOut | Select-Object FullName, Length, LastWriteTime
} finally {
    Remove-JunctionSafe $srcJunc
    foreach ($d in @($bldApp, $bldPkg, $stageDir)) {
        if (Test-Path $d) { Remove-Item $d -Recurse -Force -ErrorAction SilentlyContinue }
    }
}
