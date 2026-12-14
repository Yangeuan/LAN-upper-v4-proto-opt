# Verify that all src/*.h and src/*.cpp files listed in ScopeDemo.pro and CMakeLists.txt match.
param(
    [string]$ProjectRoot = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
)

$ErrorActionPreference = 'Stop'

function Extract-SrcFiles([string]$FilePath) {
    $text = Get-Content -Path $FilePath -Raw
    $matches = [regex]::Matches($text, 'src/[A-Za-z0-9_./-]+\.(?:h|cpp)')
    $set = New-Object 'System.Collections.Generic.HashSet[string]'
    foreach ($m in $matches) {
        if ($m.Value -ne 'src/app/main.cpp') {
            [void]$set.Add($m.Value)
        }
    }
    return $set
}

$proSet   = Extract-SrcFiles (Join-Path $ProjectRoot 'ScopeDemo.pro')
$cmakeSet = Extract-SrcFiles (Join-Path $ProjectRoot 'CMakeLists.txt')

$onlyPro   = @($proSet   | Where-Object { -not $cmakeSet.Contains($_) } | Sort-Object)
$onlyCmake = @($cmakeSet | Where-Object { -not $proSet.Contains($_)   } | Sort-Object)

if ($onlyPro.Count -eq 0 -and $onlyCmake.Count -eq 0) {
    Write-Output ("BUILD_SYNC_OK: {0} shared source/header files match exactly between ScopeDemo.pro and CMakeLists.txt" -f $proSet.Count)
    exit 0
}

if ($onlyPro.Count -gt 0) {
    Write-Error ("Only in ScopeDemo.pro: " + ($onlyPro -join ', '))
}
if ($onlyCmake.Count -gt 0) {
    Write-Error ("Only in CMakeLists.txt: " + ($onlyCmake -join ', '))
}
exit 1
