#Requires -Version 5.1
# Runs the tests of every package, or of the ones named:
#   pwsh -File scripts/test.ps1 src model win window
$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $PSScriptRoot
Push-Location $root
try {
    $env:BLOOD_DEV_JIT = '0'
    if (-not $env:BLOOD_TEST_TIMEOUT_MS) { $env:BLOOD_TEST_TIMEOUT_MS = '120000' }
    $blood = Get-Command blood.exe -ErrorAction SilentlyContinue
    if (-not $blood) {
        $candidate = Join-Path $env:LOCALAPPDATA 'Programs\Blood\bin\blood.exe'
        if (Test-Path $candidate) {
            $env:Path = (Split-Path -Parent $candidate) + ';' + $env:Path
            $blood = Get-Command blood.exe
        }
    }
    if (-not $blood) {
        Write-Error 'Blood is not installed. See https://blood-lang.org'
        exit 1
    }

    $targets = if ($args.Count -gt 0) {
        $args
    } else {
        (Get-ChildItem -Directory pkg | Sort-Object Name | Select-Object -ExpandProperty Name)
    }

    $failed = @()
    foreach ($name in $targets) {
        $dir = Join-Path 'pkg' $name
        if (-not (Get-ChildItem -Path $dir -Filter '*_tests.blood' -ErrorAction SilentlyContinue)) {
            continue
        }
        Write-Host "== $name"
        & $blood.Source test "pkg/$name"
        if ($LASTEXITCODE -ne 0) {
            $failed += $name
        }
    }

    if ($failed.Count -gt 0) {
        Write-Error ("failed: " + ($failed -join ' '))
        exit 1
    }
} finally {
    Pop-Location
}
