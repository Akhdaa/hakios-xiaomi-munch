# SPDX-License-Identifier: MIT
# Based on xiongnemo/hakios-alioth 624d7d2 and 9fa7025 devices/redmi-k40/kit/package/start.ps1.
param(
    [switch]$Check, [switch]$Storage, [switch]$Bluetooth, [switch]$InstallIPA, [switch]$LiveIPA, [switch]$NoJB,
    [switch]$Dsu, [switch]$Persist, [switch]$Archive, [switch]$UpdateDsu,
    [switch]$Apply, [switch]$DryRun, [string]$Serial = $env:ANDROID_SERIAL
)

$ErrorActionPreference = 'Stop'

. (Join-Path $PSScriptRoot 'apps-push.ps1')

$kitApps = $null
$kitSettings = @()
if (!$Check -and !$Persist -and !$UpdateDsu -and !$Archive -and !$Storage) {
    $kitApps = New-AppsPush -Root $PSScriptRoot
    $kitSettings = Read-KitSettings $PSScriptRoot
    if ($kitSettings.Count) { Write-Host "Settings (settings.txt): $($kitSettings -join ' ')" }
    if (!$DryRun) {
        # This boot's session token, for fetch-phone-log.ps1 (alioth 6753306); the next start replaces it.
        Set-Content -LiteralPath (Join-Path $PSScriptRoot 'session-token.txt') -Value $kitApps.Token -Encoding ascii
    }
}
$name = if ($NoJB) { 'run-payload-nojb.bin' } else { 'run-payload.bin' }
$source = Join-Path $PSScriptRoot $name

if (!$Dsu -and !$Persist -and !$UpdateDsu -and !$Archive) {
    if ($DryRun) {
        Write-Host 'PLAN: boot the existing RAM loader, upload system.apfs and run the kernel in RAM.'
        if ($kitApps -and (Test-Path -LiteralPath $source -PathType Leaf)) {
            $preview = Update-KitPayload -Bytes ([IO.File]::ReadAllBytes($source)) -AppsToken $kitApps.Token -BootSettings $kitSettings
            Write-Host ('  [dry run] ' + (Hide-KitBootSecrets $preview.CommandLine))
        }
        exit 0
    }
    & (Join-Path $PSScriptRoot 'boot-ios-ram.ps1') -Check:$Check -Storage:$Storage -Bluetooth:$Bluetooth `
        -InstallIPA:$InstallIPA -LiveIPA:$LiveIPA -NoJB:$NoJB
    exit $LASTEXITCODE
}

. (Join-Path $PSScriptRoot 'dsu-common.ps1')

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
            if ($DryRun -and $kitApps -and (Test-Path -LiteralPath $source -PathType Leaf)) {
                $preview = Update-KitPayload -Bytes ([IO.File]::ReadAllBytes($source)) -Dsu -AppsToken $kitApps.Token -BootSettings $kitSettings
                Write-Host ('  [dry run] ' + (Hide-KitBootSecrets $preview.CommandLine))
            }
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
        $payload = Update-KitPayload -Bytes ([IO.File]::ReadAllBytes($source)) -Dsu -DataMode $mode -AppsToken $kitApps.Token -BootSettings $kitSettings
        $temp = [IO.Path]::GetTempFileName()
        [IO.File]::WriteAllBytes($temp, $payload.Bytes)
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
        Remove-Item -LiteralPath $temp -Force
        $temp = $null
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
        Send-KitApps $kitApps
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
