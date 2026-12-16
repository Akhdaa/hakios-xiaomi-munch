# SPDX-License-Identifier: MIT
#
# get-log.ps1: the phone's log by whichever way is there, USB or Wi-Fi; only one of them is needed.
#
#   1. USB, the phone in HakiOS's loader (after iOS ended, or it went back there): the loader's copy of the log
#      (fastboot oem log: its first 256 KB and last 1 MB), as logs\hakios-<time>.log.
#   2. USB, iOS running with usb=3 usb_syslog=1: ten seconds of live kernel records, as logs\phone-usb-<time>.log.
#   3. Wi-Fi, iOS running: the whole console log of the newest boots (fetch-phone-log.ps1), as
#      logs\phone-console-<time>.zip.
#
# When neither works it says why: no phone on USB, the phone in another fastboot (the log lives in RAM
# and is gone after a reboot), no session token, the PC on another network than the phone, the phone answering but
# refusing an old token (it rebooted since start.bat), or nothing answering at all.
# The Wi-Fi address, serial numbers and the app session token are blanked out of the loader's log; the console zip
# may hold your Wi-Fi network's name: look before you share it.
#
# usage: get-log.bat [-Usb | -Wifi] [-Boots N] [-Phone IP]
#   -Usb / -Wifi  only that way          -Boots N  the newest N boots over Wi-Fi (default 2)
#   -Phone IP     the phone's address, skipping the search (else the last address found, then the PC's /24)
param([switch]$Usb, [switch]$Wifi, [int]$Boots = 2, [string]$Phone = '')
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$why = [Collections.Generic.List[string]]::new()

function Find-Tool([string]$Name) {
    $local = Join-Path $here "bin\$Name"
    if (Test-Path -LiteralPath $local -PathType Leaf) { return $local }
    $found = Get-Command $Name -ErrorAction SilentlyContinue
    if ($found) { return $found.Source }
    return $null
}

# Run a tool with a time limit, so a missing phone never leaves the window waiting (fastboot getvar waits forever).
function Invoke-Tool([string]$Exe, [string[]]$Arguments, [int]$TimeoutMs = 15000) {
    $info = [Diagnostics.ProcessStartInfo]::new($Exe)
    $info.Arguments = ($Arguments | ForEach-Object { if ($_ -match '\s') { '"' + $_ + '"' } else { $_ } }) -join ' '
    $info.UseShellExecute = $false
    $info.RedirectStandardOutput = $true
    $info.RedirectStandardError = $true
    $info.CreateNoWindow = $true
    $p = [Diagnostics.Process]::Start($info)
    $out = $p.StandardOutput.ReadToEndAsync()
    $err = $p.StandardError.ReadToEndAsync()
    if (!$p.WaitForExit($TimeoutMs)) {
        try { $p.Kill() } catch { }
        return @{ Code = -1; Text = '' }
    }
    $p.WaitForExit()
    return @{ Code = $p.ExitCode; Text = $out.Result + $err.Result }
}

function Hide-Private([string]$Text) {
    $Text = $Text -replace "`0", ''
    $Text = $Text -replace 'apps_token=\S*', 'apps_token=<hidden>'
    $Text = $Text -replace 'wifi_mac=[0-9A-Fa-f:]+', 'wifi_mac=XX:XX:XX:XX:XX:XX'
    $Text = $Text -replace '(serial[ _-]?(number|no)?[^\r\n]{0,12}?)[0-9A-Fa-f.]{4,}', '$1<hidden>'
    $Text = $Text -replace 'soc_serial=\S+', 'soc_serial=<hidden>'
    $Text = $Text -replace 'dt_serial=\S+', 'dt_serial=<hidden>'
    return $Text
}

# 1. USB: the loader. Returns 0 saved, 1 tried and failed, 2 not there.
function Get-LoaderLog {
    $fb = Find-Tool 'fastboot.exe'
    if (!$fb) { $why.Add('USB: fastboot.exe is not in bin\ or on the PATH.'); return 2 }
    $list = Invoke-Tool $fb @('devices') 10000
    $serials = @($list.Text -split "`r?`n" | Where-Object { $_ -match '\S+\s+fastboot' } | ForEach-Object { ($_ -split '\s+')[0] })
    if (!$serials.Count) {
        $why.Add('USB: no phone in fastboot on this PC (cable, driver, or the phone is still in iOS).')
        return 2
    }
    if ($serials.Count -gt 1) { $why.Add('USB: more than one phone in fastboot: leave only this one connected.'); return 1 }
    $product = Invoke-Tool $fb @('getvar', 'product') 10000
    if ($product.Text -notmatch 'product:\s*xnuloader') {
        $name = if ($product.Text -match 'product:\s*(\S+)') { $Matches[1] } else { 'unknown' }
        $why.Add("USB: the phone is in a fastboot that is not HakiOS's loader (product $name): after a reboot the log is gone.")
        return 1
    }
    Write-Host 'The phone is in HakiOS''s loader on USB: fetching its log...'
    $raw = [IO.Path]::GetTempFileName()
    try {
        $staged = Invoke-Tool $fb @('oem', 'log') 30000
        if ($staged.Code -ne 0) { $why.Add('USB: the loader could not stage its log.'); return 1 }
        $got = Invoke-Tool $fb @('get_staged', $raw) 60000
        if ($got.Code -ne 0 -or (Get-Item -LiteralPath $raw).Length -eq 0) {
            $why.Add('USB: the loader sent no log (fastboot oem log / get_staged failed).')
            return 1
        }
        $dir = Join-Path $here 'logs'
        New-Item -ItemType Directory -Force -Path $dir | Out-Null
        $out = Join-Path $dir ('hakios-' + (Get-Date -Format 'yyyyMMdd-HHmmss') + '.log')
        [IO.File]::WriteAllText($out, (Hide-Private ([IO.File]::ReadAllText($raw))))
        Write-Host ('Saved logs\{0} ({1} KB), over USB from the loader.' -f (Split-Path -Leaf $out), [int]((Get-Item $out).Length / 1KB)) -ForegroundColor Green
        return 0
    } finally {
        Remove-Item -LiteralPath $raw -Force -ErrorAction SilentlyContinue
    }
}

function Get-LiveUsbLog {
    $python = Find-Tool 'python.exe'
    if (!$python) { $why.Add('USB syslog needs Python 3.8 or later.'); return 1 }
    $script = Join-Path $here 'usbmux-winusb.py'
    try { $reply = Invoke-Tool $python @('-I', $script) 30000 } catch {
        $why.Add('USB syslog: Python could not start.')
        return 1
    }
    $saved = $false
    foreach ($line in ($reply.Text -split "`r?`n")) {
        if ($line -match '^ADDRESS ([0-9.]+)$') {
            $script:usbHint = $Matches[1]
            Write-Host ("Phone Wi-Fi address from USB: " + $script:usbHint)
        } elseif ($line -match '^FILE (phone-usb-[0-9-]+\.log)$') {
            $file = Get-Item -LiteralPath (Join-Path $here ('logs\' + $Matches[1])) -ErrorAction SilentlyContinue
            if ($file -and $file.Length -gt 0) {
                $saved = $true
                Write-Host ('USB kernel log: logs\' + $file.Name)
            }
        } elseif ($line -match '^ERROR (.+)$') {
            $why.Add("USB syslog: " + $Matches[1])
        }
    }
    if ($reply.Code -eq -1) { $why.Add('USB syslog timed out. Check pairing and the Apple USB driver.') }
    if ($reply.Code -eq 0 -and $saved) { return 0 }
    if (!$saved -and $reply.Text -notmatch '(?m)^ERROR ') {
        $why.Add('USB syslog produced no log file. Check Python, the Apple USB driver and the RAM boot options.')
    }
    return 1
}

$usbHint = ''
$code = 1
if (!$Wifi) {
    try {
        if ((Get-LoaderLog) -eq 0) { exit 0 }
    } catch {
        $why.Add('USB: the loader log could not be fetched or saved.')
    }
    if ((Get-LiveUsbLog) -eq 0) { exit 0 }
    if ($Usb) {
        $why | ForEach-Object { Write-Host $_ -ForegroundColor Yellow }
        exit 1
    }
}
# 3. Wi-Fi: fetch-phone-log.ps1 says its own reasons.
if ($why.Count) { $why | ForEach-Object { Write-Host $_ -ForegroundColor DarkGray }; Write-Host 'Trying Wi-Fi...' }
$fetch = @{ Boots = $Boots }
if ($Phone) { $fetch.Phone = $Phone } elseif ($usbHint) { $fetch.UsbHint = $usbHint }
& (Join-Path $here 'fetch-phone-log.ps1') @fetch
$code = $LASTEXITCODE
if ($code -ne 0) {
    Write-Host ''
    Write-Host 'No log fetched. With iOS running: the PC and the phone on the same Wi-Fi, booted with this start.bat.' -ForegroundColor Yellow
    Write-Host 'Or after iOS ended (back in the loader, not rebooted to Android): the phone on USB, then get-log again.' -ForegroundColor Yellow
}
exit $code
