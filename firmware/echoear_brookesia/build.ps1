# Builds the firmware from a fresh clone. See "Build & Flash" in the top-level README.
# Usage: .\build.ps1 [-Board esp_vocat_board_v1_0]
param([string]$Board = 'esp_vocat_board_v1_2')

$env:PYTHONUTF8 = '1'

if (-not (Get-Command idf.py -ErrorAction SilentlyContinue)) {
    $idfPath = if ($env:IDF_PATH) { $env:IDF_PATH } else { Join-Path $HOME 'esp\esp-idf' }
    . (Join-Path $idfPath 'export.ps1')
}

$framework = Join-Path $PSScriptRoot '..\..\..\esp-brookesia'
if (-not (Test-Path $framework)) {
    Write-Error "ESP-Brookesia not found. Clone it next to this repository: $([IO.Path]::GetFullPath($framework))"
    exit 1
}

Push-Location $PSScriptRoot
try {
    # Board pins, partitions and PSRAM settings. "idf.py build" picks these up when it creates sdkconfig.
    if (-not (Test-Path 'components\gen_bmgr_codes\board_manager.defaults')) {
        idf.py gen-bmgr-config -b $Board
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    }
    idf.py build
    exit $LASTEXITCODE
} finally {
    Pop-Location
}
