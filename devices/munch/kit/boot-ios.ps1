# SPDX-License-Identifier: MIT
# Based on xiongnemo/hakios-alioth 624d7d2 and 9fa7025 devices/redmi-k40/kit/package/start.ps1.
param(
    [switch]$Check, [switch]$Storage, [switch]$Bluetooth, [switch]$InstallIPA, [switch]$LiveIPA, [switch]$NoJB,
    [switch]$Dsu, [switch]$Persist, [switch]$Archive, [switch]$UpdateDsu,
    [switch]$Apply, [switch]$DryRun, [string]$Serial = $env:ANDROID_SERIAL
)

$ErrorActionPreference = 'Stop'

if (!$Dsu -and !$Persist -and !$UpdateDsu -and !$Archive) {
    if ($DryRun) {
        Write-Host 'PLAN: boot the existing RAM loader, upload system.apfs and run the kernel in RAM.'
        exit 0
    }
    & (Join-Path $PSScriptRoot 'boot-ios-ram.ps1') -Check:$Check -Storage:$Storage -Bluetooth:$Bluetooth `
        -InstallIPA:$InstallIPA -LiveIPA:$LiveIPA -NoJB:$NoJB
    exit $LASTEXITCODE
}

. (Join-Path $PSScriptRoot 'dsu-common.ps1')

function New-DsuPayload([string]$Source, [string]$Destination, [int]$DataMode) {
    $bytes = [IO.File]::ReadAllBytes($Source)
    if ($bytes.Length -lt 32 -or $bytes.Length -gt 63MB -or [BitConverter]::ToUInt32($bytes, 0) -ne 0x50554e58 -or
        [BitConverter]::ToUInt32($bytes, 4) -ne $bytes.Length - 8) {
        throw 'Invalid XNUP payload.'
    }
    $out = New-Object IO.MemoryStream
    $seen = @{}
    try {
        $out.Write($bytes, 0, 8)
        for ($at = 8; $at + 24 -le $bytes.Length;) {
            $name = [Text.Encoding]::ASCII.GetString($bytes, $at, 16).TrimEnd([char]0)
            $len = [BitConverter]::ToUInt32($bytes, $at + 16)
            if (!$name) { break }
            $pad = [int]([Math]::Ceiling($len / 16.0) * 16)
            if ($seen.ContainsKey($name) -or $len -eq 0 -or $pad -gt $bytes.Length - $at - 24 -or
                $name -notin @('kernel', 'ramdisk', 'cmdline', 'kernel.ver')) {
                throw 'Payload entries are incompatible with DSU boot.'
            }
            $seen[$name] = $true
            if ($name -ne 'cmdline') {
                $out.Write($bytes, $at, 24 + $pad)
            } else {
                $settings = [Text.Encoding]::ASCII.GetString($bytes, $at + 24, $len).TrimEnd([char]0)
                if ($settings -match '(?:^|\s)(?:dsu_\w+|ufs(?:_\w+)?|root_apfs|var_store|var_hfs(?:_new)?|rd)=' -or
                    ($DataMode -and $settings -match '(?:^|\s)(?:munch_passcode|usb|usb_gadget|otg|usbmsc)=[1-9]')) {
                    throw 'The payload already selects a storage, USB or passcode mode incompatible with DSU.'
                }
                $epoch = [DateTimeOffset]::UtcNow.ToUnixTimeSeconds()
                $settings = $settings -replace '(?<!\S)epoch=\d+(?=\s|$)', "epoch=$epoch"
                if ($DataMode -eq 1) { $settings = 'dsu_data=1 dsu_newfs=1 ' + $settings }
                if ($DataMode -eq 2) { $settings = 'dsu_data=2 ' + $settings }
                if ($settings.Length -gt 703) { throw 'The boot arguments exceed the DSU handoff budget.' }
                $entry = [Text.Encoding]::ASCII.GetBytes($settings + [char]0)
                $out.Write($bytes, $at, 16)
                $length = [BitConverter]::GetBytes([uint32]$entry.Length)
                $out.Write($length, 0, 4)
                $out.Write((New-Object byte[] 4), 0, 4)
                $out.Write($entry, 0, $entry.Length)
                for ($i = $entry.Length; $i % 16; $i++) { $out.WriteByte(0) }
            }
            $at += 24 + $pad
        }
        if (!$seen.kernel -or !$seen.ramdisk -or !$seen.cmdline -or
            $at -ne $bytes.Length - 24 -or $out.Length + 24 -gt 63MB) {
            throw 'The DSU boot needs a kernel, a small ramdisk and a command line.'
        }
        $out.Write((New-Object byte[] 24), 0, 24)
        $payload = $out.ToArray()
        [BitConverter]::GetBytes([uint32]($payload.Length - 8)).CopyTo($payload, 4)
        [IO.File]::WriteAllBytes($Destination, $payload)
    } finally {
        $out.Dispose()
    }
}

$temp = $null
$target = ''
$started = $false
try {
    if ($Storage -or $Bluetooth -or $InstallIPA -or $LiveIPA -or
        ($Archive -and !$Persist) -or ($UpdateDsu -and ($Persist -or $Dsu)) -or ($Dsu -and $Persist)) {
        throw 'Choose one DSU mode.'
    }
    if ($DryRun -or $Check -or (($Persist -or $UpdateDsu) -and !$Apply)) {
        Write-Host 'PLAN: check the disabled DSU in Android, boot the Munch loader into RAM, and bind the active Android DSU map.'
        if ($UpdateDsu) {
            Write-Host 'PLAN: stage and verify system.apfs in RAM, then list all system_gsi write ranges before confirming UPDATE.'
        } elseif ($Persist) {
            $mode = if ($Archive) { 'archive slots at offsets 8 GiB and 10 GiB' } else { 'HFS+ from offset 1 MiB' }
            Write-Host "PLAN: load and verify system_gsi, then list userdata_gsi claim marker and $mode before confirming KEEP."
        } else {
            Write-Host 'PLAN: load and verify system_gsi into RAM, then boot with RAM-backed /private/var.'
        }
        exit 0
    }

    $size = Get-DsuLocalSize
    $loader = Join-Path $PSScriptRoot 'xnu-usb.img'
    if (!(Test-Path -LiteralPath $loader -PathType Leaf)) { throw 'xnu-usb.img is missing.' }
    $mode = if (!$Persist) { 0 } elseif ($Archive) { 2 } else { 1 }
    if ($mode -and !(Test-Path -LiteralPath (Join-Path $PSScriptRoot 'dsu-data-ready.txt') -PathType Leaf)) {
        throw 'This package needs a DSU-enabled kernel and userland prebuilts for keep-data.'
    }
    if (!$UpdateDsu) {
        $name = if ($NoJB) { 'run-payload-nojb.bin' } else { 'run-payload.bin' }
        $temp = [IO.Path]::GetTempFileName()
        New-DsuPayload (Join-Path $PSScriptRoot $name) $temp $mode
    }

    Assert-DsuAndroid
    Assert-DsuInstalled (Get-DsuStatus)
    $sizes = Get-DsuImageSizes
    if ($mode -and $sizes.userdata_gsi -lt $DsuMinimumData) { throw 'This DSU has no iOS data area.' }
    if ((Get-DsuFastbootDevice)) { throw 'Disconnect other fastboot devices before rebooting Munch.' }
    $binding = Get-DsuBinding
    try { $null = Invoke-DsuAdb @('reboot', 'bootloader') 15 } catch { }
    $stock = Wait-DsuFastboot 'munch' 75
    try { $null = Invoke-DsuFastboot $stock @('boot', $loader) 20 } catch { }
    $target = Wait-DsuFastboot 'xnuloader' 45
    $null = Invoke-DsuFastboot $target (@('oem', 'dsu', 'bind') + $binding) 120

    if ($UpdateDsu) {
        $null = Invoke-DsuFastboot $target @('oem', 'ramdisk') 15
        $null = Invoke-DsuFastboot $target @('stage', $DsuImage) 300
        Assert-DsuVerify $target
        Write-Host (Invoke-DsuFastboot $target @('oem', 'dsu', 'plan', 'write') 120)
        Confirm-Dsu 'UPDATE'
        $null = Invoke-DsuFastboot $target @('oem', 'dsu', 'write') 300
        Write-Host 'system_gsi updated and read back successfully. Returning to Android.'
        $null = Invoke-DsuFastboot $target @('reboot') 15
    } else {
        $null = Invoke-DsuFastboot $target @('stage', $temp) 60
        $hex = $size.ToString('x')
        $null = Invoke-DsuFastboot $target @('oem', 'dsu', 'load', $hex) 120
        Assert-DsuVerify $target
        if ($Persist) {
            $plan = if ($Archive) { 'archive' } else { 'hfs' }
            Write-Host (Invoke-DsuFastboot $target @('oem', 'dsu', 'plan', $plan) 120)
            Write-Host 'The kernel may write in these userdata_gsi ranges for the session.'
            Confirm-Dsu 'KEEP'
        }
        $null = Invoke-DsuFastboot $target @('oem', 'run')
        $started = $true
        Start-Sleep -Seconds 2
        if ((Invoke-DsuFastboot $target @('getvar', 'result')) -notmatch '\bresult:\s+running\b') {
            throw 'The kernel did not start. Check the loader log without publishing device identifiers.'
        }
        Write-Host 'The kernel started. Allow about 30-45 seconds for iOS to appear.'
    }
    exit 0
} catch {
    if ($target -and !$started) {
        try { $null = Invoke-DsuFastboot $target @('oem', 'dsu', 'unbind') 5 } catch { }
    }
    Write-Host ("DSU boot stopped. " + $_.Exception.Message) -ForegroundColor Red
    exit 1
} finally {
    if ($temp) { Remove-Item -LiteralPath $temp -Force -ErrorAction SilentlyContinue }
}
