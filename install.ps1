#Requires -Version 5.1
<#
.SYNOPSIS
    Installs or updates Napkin Canvas on Windows (x86-64) without administrator rights.

.DESCRIPTION
    Downloads the newest Windows release zip, checks its SHA-256 against SHA256SUMS,
    unpacks "Napkin Canvas.exe" and licence notices into %LOCALAPPDATA%\Programs\Napkin Canvas,
    puts the CLI shim into %LOCALAPPDATA%\Programs\Napkin Canvas\cli on your user PATH,
    and creates a Start Menu shortcut named "Napkin Canvas".

    For tests: set NAPKIN_DOWNLOAD to a local release folder or URL, and
    NAPKIN_INSTALL_DIR to override the destination folder (skips PATH and Start Menu).
#>
$ErrorActionPreference = 'Stop'

function Stop-Install([string]$Message) {
    throw "Napkin Canvas was not installed: $Message"
}

function Set-UserPath([string]$AddDir, [string]$RemoveDir) {
    $regPath = 'HKCU:\Environment'
    $current = (Get-ItemProperty -Path $regPath -Name Path -ErrorAction SilentlyContinue).Path
    $parts = @()
    if ($current) {
        $parts = $current -split ';' | Where-Object { $_ -ne '' }
    }
    $addNorm = $AddDir.TrimEnd('\').ToLowerInvariant()
    $remNorm = if ($RemoveDir) { $RemoveDir.TrimEnd('\').ToLowerInvariant() } else { '' }
    $kept = @()
    $found = $false
    $changed = $false
    foreach ($p in $parts) {
        $norm = $p.TrimEnd('\').ToLowerInvariant()
        if ($remNorm -and $norm -eq $remNorm) {
            $changed = $true
            continue
        }
        if ($norm -eq $addNorm) { $found = $true }
        $kept += $p
    }
    if (-not $found) {
        $kept += $AddDir
        $changed = $true
    }
    if ($changed) {
        Set-ItemProperty -Path $regPath -Name Path -Value ($kept -join ';')
    }
    return (-not $found)
}

function New-StartMenuShortcut([string]$TargetExe) {
    $programsDir = [Environment]::GetFolderPath('Programs')
    if (-not $programsDir) { return $null }
    $oldShortcut = Join-Path $programsDir 'Napkin.lnk'
    if (Test-Path -LiteralPath $oldShortcut) { Remove-Item -LiteralPath $oldShortcut -Force -ErrorAction SilentlyContinue }
    $shortcutPath = Join-Path $programsDir 'Napkin Canvas.lnk'
    $shell = New-Object -ComObject WScript.Shell
    $sc = $shell.CreateShortcut($shortcutPath)
    $sc.TargetPath = $TargetExe
    $sc.WorkingDirectory = Split-Path -Parent $TargetExe
    $sc.IconLocation = "$TargetExe,0"
    $sc.Description = 'Napkin Canvas'
    $sc.Save()
    return $shortcutPath
}

if ([Environment]::Is64BitOperatingSystem -eq $false) {
    Stop-Install 'Napkin Canvas requires 64-bit Windows 10 or 11 (x86-64).'
}

$from = if ($env:NAPKIN_DOWNLOAD) { $env:NAPKIN_DOWNLOAD } else { 'https://github.com/rassul-red/napkin-canvas/releases/latest/download' }
$installDir = if ($env:NAPKIN_INSTALL_DIR) { $env:NAPKIN_INSTALL_DIR } else { Join-Path $env:LOCALAPPDATA 'Programs\Napkin Canvas' }
$isLocal = Test-Path -LiteralPath $from -PathType Container

$work = Join-Path ([IO.Path]::GetTempPath()) ("napkin-canvas-install-" + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Force -Path $work | Out-Null

try {
    Write-Host 'Downloading Napkin Canvas...'
    $sumsFile = Join-Path $work 'SHA256SUMS'
    if ($isLocal) {
        $srcSums = Join-Path $from 'SHA256SUMS-windows.txt'
        if (-not (Test-Path -LiteralPath $srcSums)) { $srcSums = Join-Path $from 'SHA256SUMS' }
        if (-not (Test-Path -LiteralPath $srcSums)) { Stop-Install "missing SHA256SUMS in $from" }
        Copy-Item -LiteralPath $srcSums -Destination $sumsFile
    } else {
        $url = "$($from.TrimEnd('/'))/SHA256SUMS-windows.txt"
        try {
            Invoke-WebRequest -UseBasicParsing -Uri $url -OutFile $sumsFile
        } catch {
            Invoke-WebRequest -UseBasicParsing -Uri "$($from.TrimEnd('/'))/SHA256SUMS" -OutFile $sumsFile
        }
    }

    $zipName = $null
    $expectedHash = $null
    foreach ($line in Get-Content -LiteralPath $sumsFile) {
        if ($line -match '^([0-9a-fA-F]{64})\s+\*?(Napkin-Canvas-[0-9A-Za-z.-]+-windows-x86_64\.zip)$') {
            $expectedHash = $Matches[1].ToLowerInvariant()
            $zipName = $Matches[2]
            break
        }
    }
    if (-not $zipName) {
        Stop-Install "SHA256SUMS does not list a Windows x86-64 archive."
    }

    $zipPath = Join-Path $work $zipName
    if ($isLocal) {
        Copy-Item -LiteralPath (Join-Path $from $zipName) -Destination $zipPath
    } else {
        Invoke-WebRequest -UseBasicParsing -Uri "$($from.TrimEnd('/'))/$zipName" -OutFile $zipPath
    }

    $actualHash = (Get-FileHash -LiteralPath $zipPath -Algorithm SHA256).Hash.ToLowerInvariant()
    if ($actualHash -ne $expectedHash) {
        Stop-Install "checksum mismatch for $zipName. The download may be damaged: try again."
    }

    $stage = Join-Path $work 'stage'
    Expand-Archive -LiteralPath $zipPath -DestinationPath $stage -Force
    $exe = Join-Path $stage 'Napkin Canvas.exe'
    $cli = Join-Path $stage 'cli\napkin.com'
    if (-not (Test-Path -LiteralPath $exe)) {
        Stop-Install "the archive does not contain Napkin Canvas.exe."
    }
    $probe = if (Test-Path -LiteralPath $cli) { $cli } else { $exe }
    $verLines = @(& $probe --version 2>&1)
    if ($LASTEXITCODE -ne 0 -or $verLines.Count -eq 0) {
        Stop-Install "staged napkin failed smoke check."
    }
    $ver = [string]$verLines[0]

    New-Item -ItemType Directory -Force -Path $installDir | Out-Null
    foreach ($stale in @('napkin.com', 'napkin.exe')) {
        $p = Join-Path $installDir $stale
        if (Test-Path -LiteralPath $p) { Remove-Item -LiteralPath $p -Force }
    }
    Copy-Item -Path (Join-Path $stage '*') -Destination $installDir -Recurse -Force

    $cliDir = Join-Path $installDir 'cli'
    $pathTarget = if (Test-Path -LiteralPath (Join-Path $cliDir 'napkin.com')) { $cliDir } else { $installDir }
    $addedPath = $false
    $shortcut = $null
    if (-not $env:NAPKIN_INSTALL_DIR) {
        $removeOld = if ($pathTarget -ne $installDir) { $installDir } else { '' }
        $addedPath = Set-UserPath $pathTarget $removeOld
        $shortcut = New-StartMenuShortcut (Join-Path $installDir 'Napkin Canvas.exe')
    }

    Write-Host "Installed $ver to: $installDir"
    if ($shortcut) {
        Write-Host "Created Start Menu shortcut: Napkin Canvas"
    }
    if ($addedPath) {
        Write-Host "Added '$pathTarget' to your user PATH. Open a new terminal to run 'napkin'."
    }
    Write-Host ''
    Write-Host 'Next:'
    Write-Host '  1. Open the app:      launch "Napkin Canvas" from the Start Menu, or run "napkin open"'
    Write-Host '  2. Connect an agent:  press "Copy agent instructions" in the app and paste the text into the agent chat.'
} finally {
    Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
}
