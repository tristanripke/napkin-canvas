#Requires -Version 5.1
# Builds the Windows x86-64 release zip and SHA256SUMS-windows.txt into target/release-files.
$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $PSScriptRoot
Push-Location $root
try {
    & (Join-Path $PSScriptRoot 'build.ps1')
    if ($LASTEXITCODE -ne 0) {
        Write-Error "build.ps1 failed with exit code $LASTEXITCODE"
        exit $LASTEXITCODE
    }
    $binary = Join-Path $root 'target\release\Napkin Canvas.exe'
    $shim = Join-Path $root 'target\release\cli\napkin.com'
    if (-not (Test-Path -LiteralPath $shim)) {
        Write-Error "Missing console shim: $shim"
        exit 1
    }
    $verLines = @(& $shim --version 2>&1)
    $verLine = if ($verLines.Count -gt 0) { [string]$verLines[0] } else { '' }
    if ($LASTEXITCODE -ne 0 -or $verLine -notmatch '^napkin\s+(\S+)$') {
        Write-Error "Failed to read version from $shim"
        exit 1
    }
    $version = $Matches[1]

    $out = Join-Path $root 'target\release-files'
    if (Test-Path -LiteralPath $out) { Remove-Item -LiteralPath $out -Recurse -Force }
    New-Item -ItemType Directory -Force -Path $out | Out-Null

    $work = Join-Path ([IO.Path]::GetTempPath()) ("napkin-release-" + [Guid]::NewGuid().ToString('N'))
    $stage = Join-Path $work 'stage'
    $licences = Join-Path $stage 'licences'
    New-Item -ItemType Directory -Force -Path $licences | Out-Null

    try {
        Copy-Item -LiteralPath $binary -Destination (Join-Path $stage 'Napkin Canvas.exe')
        New-Item -ItemType Directory -Force -Path (Join-Path $stage 'cli') | Out-Null
        Copy-Item -LiteralPath $shim -Destination (Join-Path $stage 'cli\napkin.com')
        Copy-Item -LiteralPath 'LICENSE' -Destination (Join-Path $stage 'LICENSE')
        Copy-Item -LiteralPath 'THIRD-PARTY-NOTICES.md' -Destination (Join-Path $stage 'THIRD-PARTY-NOTICES.md')

        foreach ($text in @('LICENSE', 'THIRD-PARTY-NOTICES.md')) {
            Copy-Item -LiteralPath $text -Destination (Join-Path $licences $text)
        }
        Get-ChildItem -Path 'pkg' -Filter 'LICENSE-THIRD-PARTY' -Recurse | ForEach-Object {
            $rel = $_.FullName.Substring($root.Length + 1)
            $dst = Join-Path $licences $rel
            New-Item -ItemType Directory -Force -Path (Split-Path -Parent $dst) | Out-Null
            Copy-Item -LiteralPath $_.FullName -Destination $dst
        }

        $bloodRoot = $env:BLOOD_HOME
        if (-not $bloodRoot) {
            $bloodCmd = Get-Command blood.exe -ErrorAction SilentlyContinue
            if ($bloodCmd) { $bloodRoot = Split-Path -Parent (Split-Path -Parent $bloodCmd.Source) }
            else { $bloodRoot = Join-Path $env:LOCALAPPDATA 'Programs\Blood' }
        }
        $bloodLic = Join-Path $licences 'blood'
        New-Item -ItemType Directory -Force -Path $bloodLic | Out-Null
        foreach ($text in @('LICENSE', 'THIRD-PARTY-NOTICES.md', 'UNICODE-LICENSE.txt')) {
            $src = Join-Path $bloodRoot $text
            if (Test-Path -LiteralPath $src) {
                Copy-Item -LiteralPath $src -Destination (Join-Path $bloodLic $text)
            }
        }

        $zipName = "Napkin-Canvas-$version-windows-x86_64.zip"
        $zipPath = Join-Path $out $zipName
        Compress-Archive -Path (Join-Path $stage '*') -DestinationPath $zipPath -CompressionLevel Optimal

        $hash = (Get-FileHash -LiteralPath $zipPath -Algorithm SHA256).Hash.ToLowerInvariant()
        "$hash  $zipName" | Set-Content -Path (Join-Path $out 'SHA256SUMS-windows.txt') -Encoding ascii

        # Verify the zip unpacks and runs cleanly (both CLI shim and GUI binary subsystem).
        $checkDir = Join-Path $work 'check'
        Expand-Archive -LiteralPath $zipPath -DestinationPath $checkDir -Force
        $gotLines = @(& (Join-Path $checkDir 'cli\napkin.com') --version 2>&1)
        $got = if ($gotLines.Count -gt 0) { [string]$gotLines[0] } else { '' }
        if ($LASTEXITCODE -ne 0 -or $got -ne "napkin $version") {
            Write-Error "Unpacked cli\napkin.com failed version check (got: $got)"
            exit 1
        }
        $exeBytes = [IO.File]::ReadAllBytes((Join-Path $checkDir 'Napkin Canvas.exe'))
        $pe = [BitConverter]::ToInt32($exeBytes, 0x3C)
        $sub = [BitConverter]::ToUInt16($exeBytes, $pe + 24 + 68)
        if ($sub -ne 2) {
            Write-Error "Unpacked Napkin Canvas.exe expected GUI subsystem 2, got $sub"
            exit 1
        }

        Write-Host "Built $zipPath"
        Get-Content -LiteralPath (Join-Path $out 'SHA256SUMS-windows.txt')
    } finally {
        Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
    }
} finally {
    Pop-Location
}
