$ErrorActionPreference = 'Stop'

$qtRoot   = "C:\Qt\Qt5.14.2\5.14.2\mingw73_64"
$qtBin    = "$qtRoot\bin"
$mgwBin   = "C:\Qt\Qt5.14.2\Tools\mingw730_64\bin"
$env:PATH = "$qtBin;$mgwBin;$env:PATH"

$appName   = "加固型分布式存储示波器"
$srcReal   = Split-Path -Parent $PSScriptRoot
$repoRoot  = Split-Path -Parent $srcReal
$outRoot   = Join-Path $repoRoot "outputs\$appName"
$portable  = Join-Path $outRoot  "${appName}_绿色免安装版"
$dateTag   = Get-Date -Format "yyyyMMdd"
$zipOut    = Join-Path $outRoot  "${appName}_绿色免安装版_${dateTag}.zip"

$srcJunc   = "C:\tmp\pdaq_v4_src"
$bldApp    = "C:\tmp\pdaq_v4_portable_bld"
$stageDir  = "C:\tmp\pdaq_v4_portable_stage"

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
    foreach ($d in @($bldApp, $stageDir)) {
        if (Test-Path $d) { Remove-Item $d -Recurse -Force }
        New-Item -ItemType Directory -Path $d -Force | Out-Null
    }
    cmd /c mklink /J "$srcJunc" "$srcReal" | Out-Null

    Write-Host "=== [1/4] Clean Release Build ($appName, Qt 5.14.2 MinGW64) ==="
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
        Copy-Item "$qtBin\$dll" $stageDir -Force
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

    Write-Host "=== [3/4] Audit Transitive DLL Dependencies ==="
    $objdump = "$mgwBin\objdump.exe"
    @'
import os, re, subprocess, sys

stage_dir, objdump = sys.argv[1], sys.argv[2]
sys32 = os.path.join(os.environ.get("SystemRoot", r"C:\Windows"), "System32")
packaged = {f.lower() for f in os.listdir(stage_dir) if f.lower().endswith(".dll")}
sys_dlls = {f.lower() for f in os.listdir(sys32) if f.lower().endswith(".dll")}
extra_win = {
    "kernel32.dll", "user32.dll", "gdi32.dll", "shell32.dll", "advapi32.dll",
    "ole32.dll", "oleaut32.dll", "uuid.dll", "comdlg32.dll", "comctl32.dll",
    "msvcrt.dll", "ws2_32.dll", "iphlpapi.dll", "netapi32.dll", "mpr.dll",
    "winmm.dll", "imm32.dll", "uxtheme.dll", "dwmapi.dll", "wtsapi32.dll",
    "userenv.dll", "version.dll", "shlwapi.dll", "crypt32.dll", "dnsapi.dll",
    "secur32.dll", "rpcrt4.dll", "setupapi.dll", "winspool.drv", "opengl32.dll",
}

missing = []
checked = 0
for root, _, names in os.walk(stage_dir):
    for name in sorted(names):
        if not name.lower().endswith((".exe", ".dll")):
            continue
        full = os.path.join(root, name)
        rel = os.path.relpath(full, stage_dir)
        out = subprocess.check_output([objdump, "-p", full], text=True, errors="replace")
        deps = re.findall(r"DLL Name:\s+(\S+)", out)
        checked += 1
        for d in deps:
            dl = d.lower()
            if dl not in packaged and dl not in sys_dlls and dl not in extra_win:
                missing.append((rel, d))

if missing:
    print("MISSING_DEPS:", missing)
    sys.exit(1)
print(f"DEP_AUDIT_OK: checked={checked} binaries, 0 missing external DLLs")
'@ | python - $stageDir $objdump
    if ($LASTEXITCODE -ne 0) { throw "Dependency audit failed" }

    Write-Host "=== [4/4] Publish Portable Folder & ZIP Archive ==="
    New-Item -ItemType Directory -Path $outRoot -Force | Out-Null
    if (Test-Path $portable) { Remove-Item $portable -Recurse -Force }
    Copy-Item $stageDir $portable -Recurse -Force

    if (Test-Path $zipOut) { Remove-Item $zipOut -Force }
    @'
import os, sys, zipfile

src_dir, zip_path = sys.argv[1], sys.argv[2]
top_name = os.path.basename(os.path.normpath(src_dir))
file_count = 0
raw_bytes = 0
with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
    for root, _, names in os.walk(src_dir):
        for name in sorted(names):
            full = os.path.join(root, name)
            rel = os.path.relpath(full, src_dir).replace("\\", "/")
            arcname = f"{top_name}/{rel}"
            zf.write(full, arcname)
            file_count += 1
            raw_bytes += os.path.getsize(full)
zip_bytes = os.path.getsize(zip_path)
print(f"ZIP_OK: files={file_count} raw={raw_bytes/1048576:.2f}MB zip={zip_bytes/1048576:.2f}MB")
'@ | python - $portable $zipOut
    if ($LASTEXITCODE -ne 0) { throw "ZIP creation failed" }

    $localRelExe = Join-Path $srcReal "release\ScopeDemo.exe"
    try {
        Copy-Item $builtAppExe $localRelExe -Force -ErrorAction Stop
    } catch {
        Write-Host "Note: skipped updating $localRelExe (file in use)"
    }

    Write-Host "=== Portable Package Complete ==="
    Write-Host "Folder : $portable"
    Get-Item $zipOut | Select-Object FullName, Length, LastWriteTime
} finally {
    Remove-JunctionSafe $srcJunc
    foreach ($d in @($bldApp, $stageDir)) {
        if (Test-Path $d) { Remove-Item $d -Recurse -Force -ErrorAction SilentlyContinue }
    }
}
