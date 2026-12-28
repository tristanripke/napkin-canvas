#Requires -Version 5.1
# Builds target/release/Napkin Canvas.exe (Windows GUI subsystem with embedded app icon, no
# console window on double-click) and target/release/cli/napkin.com (tiny console shim placed on
# PATH so `napkin` works synchronously from PowerShell and cmd). Needs Blood (blood-lang.org),
# Clang 16+, lld-link, Visual Studio C++ Build Tools, and a Windows SDK.
$ErrorActionPreference = 'Stop'

function Embed-WindowsIcon([string]$ExePath, [string]$IcoPath) {
    if (-not (Test-Path -LiteralPath $IcoPath)) { return }
    Add-Type -TypeDefinition @"
using System;
using System.IO;
using System.Runtime.InteropServices;

public static class NkIconEmbed {
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    private static extern IntPtr BeginUpdateResourceW(string pFileName, bool bDeleteExistingResources);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool UpdateResourceW(IntPtr hUpdate, IntPtr lpType, IntPtr lpName, ushort wLanguage, byte[] lpData, uint cbData);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool EndUpdateResourceW(IntPtr hUpdate, bool fDiscard);

    public static void Embed(string exePath, string icoPath) {
        byte[] ico = File.ReadAllBytes(icoPath);
        if (ico.Length < 6) throw new InvalidDataException("Invalid ICO file");
        ushort reserved = BitConverter.ToUInt16(ico, 0);
        ushort type = BitConverter.ToUInt16(ico, 2);
        ushort count = BitConverter.ToUInt16(ico, 4);
        if (reserved != 0 || type != 1 || count == 0 || ico.Length < 6 + count * 16)
            throw new InvalidDataException("Invalid ICO header");

        IntPtr h = BeginUpdateResourceW(exePath, false);
        if (h == IntPtr.Zero) throw new InvalidOperationException("BeginUpdateResourceW failed: " + Marshal.GetLastWin32Error());

        bool ok = false;
        try {
            byte[] grp = new byte[6 + count * 14];
            Buffer.BlockCopy(ico, 0, grp, 0, 6);
            for (int i = 0; i < count; i++) {
                int srcOff = 6 + i * 16;
                int dstOff = 6 + i * 14;
                uint bytesInRes = BitConverter.ToUInt32(ico, srcOff + 8);
                uint imgOff = BitConverter.ToUInt32(ico, srcOff + 12);
                byte[] img = new byte[bytesInRes];
                Buffer.BlockCopy(ico, (int)imgOff, img, 0, (int)bytesInRes);
                ushort iconId = (ushort)(i + 1);
                if (!UpdateResourceW(h, (IntPtr)3, (IntPtr)iconId, 0, img, bytesInRes))
                    throw new InvalidOperationException("UpdateResourceW RT_ICON failed: " + Marshal.GetLastWin32Error());
                Buffer.BlockCopy(ico, srcOff, grp, dstOff, 12);
                grp[dstOff + 12] = (byte)(iconId & 0xFF);
                grp[dstOff + 13] = (byte)((iconId >> 8) & 0xFF);
            }
            if (!UpdateResourceW(h, (IntPtr)14, (IntPtr)1, 0, grp, (uint)grp.Length))
                throw new InvalidOperationException("UpdateResourceW RT_GROUP_ICON failed: " + Marshal.GetLastWin32Error());
            ok = true;
        } finally {
            if (!EndUpdateResourceW(h, !ok) && ok)
                throw new InvalidOperationException("EndUpdateResourceW failed: " + Marshal.GetLastWin32Error());
        }
    }
}
"@
    [NkIconEmbed]::Embed($ExePath, $IcoPath)
}

function Set-WindowsGuiSubsystem([string]$ExePath) {
    $bytes = [IO.File]::ReadAllBytes($ExePath)
    if ($bytes.Length -lt 0x100 -or $bytes[0] -ne 0x4D -or $bytes[1] -ne 0x5A) {
        throw "Not a valid PE binary: $ExePath"
    }
    $pe = [BitConverter]::ToInt32($bytes, 0x3C)
    if ($pe -lt 0 -or ($pe + 24 + 70) -gt $bytes.Length) {
        throw "Invalid PE header offset in $ExePath"
    }
    if ($bytes[$pe] -ne 0x50 -or $bytes[$pe + 1] -ne 0x45 -or $bytes[$pe + 2] -ne 0 -or $bytes[$pe + 3] -ne 0) {
        throw "Missing PE signature in $ExePath"
    }
    $magic = [BitConverter]::ToUInt16($bytes, $pe + 24)
    if ($magic -ne 0x20B -and $magic -ne 0x10B) {
        throw "Unexpected PE OptionalHeader magic 0x$($magic.ToString('X')) in $ExePath"
    }
    # OptionalHeader.Subsystem is at offset 68 in both PE32 and PE32+; 2 = IMAGE_SUBSYSTEM_WINDOWS_GUI.
    $subOff = $pe + 24 + 68
    $bytes[$subOff] = 2
    $bytes[$subOff + 1] = 0
    # Clear CheckSum (offset 64) so Windows never rejects a stale checksum.
    $chkOff = $pe + 24 + 64
    $bytes[$chkOff] = 0
    $bytes[$chkOff + 1] = 0
    $bytes[$chkOff + 2] = 0
    $bytes[$chkOff + 3] = 0
    [IO.File]::WriteAllBytes($ExePath, $bytes)
}

function Find-Clang {
    $c = Get-Command clang.exe -ErrorAction SilentlyContinue
    if ($c) { return $c.Source }
    $candidates = @(
        'C:\Program Files\LLVM\bin\clang.exe',
        'C:\Program Files (x86)\LLVM\bin\clang.exe',
        'C:\Program Files\Microsoft Visual Studio\2022\BuildTools\VC\Tools\Llvm\x64\bin\clang.exe',
        'C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Tools\Llvm\x64\bin\clang.exe',
        'C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Tools\Llvm\x64\bin\clang.exe'
    )
    foreach ($p in $candidates) {
        if (Test-Path -LiteralPath $p) { return $p }
    }
    return $null
}

$root = Split-Path -Parent $PSScriptRoot
Push-Location $root
try {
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

    New-Item -ItemType Directory -Force -Path 'target\release\cli' | Out-Null
    foreach ($stale in @('target\release\napkin.com', 'target\release\napkin.exe')) {
        $p = Join-Path $root $stale
        if (Test-Path -LiteralPath $p) { Remove-Item -LiteralPath $p -Force -ErrorAction SilentlyContinue }
    }

    if (-not (Test-Path -LiteralPath '.blood\pkgs')) {
        & $blood.Source pkg fetch
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    }

    & $blood.Source build --release pkg/napkin -o 'target/release/Napkin Canvas.exe'
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

    $exePath = Join-Path $root 'target\release\Napkin Canvas.exe'
    Embed-WindowsIcon $exePath (Join-Path $root 'packaging\windows\napkin.ico')
    Set-WindowsGuiSubsystem $exePath

    $clang = Find-Clang
    if (-not $clang) {
        Write-Error 'clang.exe was not found; needed to build target/release/cli/napkin.com'
        exit 1
    }
    $shimSrc = Join-Path $root 'pkg\mac\native\napkin_cli.c'
    $shimOut = Join-Path $root 'target\release\cli\napkin.com'
    & $clang -O2 -fuse-ld=lld '-Wl,/SUBSYSTEM:CONSOLE' $shimSrc -o $shimOut -lkernel32
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
} finally {
    Pop-Location
}
