# SPDX-License-Identifier: MIT
# Based on xiongnemo/hakios-alioth 624d7d2 devices/redmi-k40/kit/package/dsu.ps1.

$DsuSystemBytes = [int64]4GB
$DsuMinimumData = [int64]12GB
$DsuKeepFree = [int64]10GB
$DsuImage = Join-Path $PSScriptRoot 'system.apfs'
$DsuAdb = Join-Path $PSScriptRoot 'bin\adb.exe'
$DsuFastboot = Join-Path $PSScriptRoot 'bin\fastboot.exe'
$DsuDataDir = '/data/gsi/dsu/dsu'
$DsuMapFile = '/metadata/gsi/dsu/dsu/lp_metadata'

function Invoke-DsuTool([string]$Tool, [string[]]$Arguments, [int]$Timeout = 30) {
    $start = New-Object Diagnostics.ProcessStartInfo
    $start.FileName = $Tool
    # Quote Windows argv, including literal quotes inside the Android shell argument.
    $start.Arguments = ($Arguments | ForEach-Object {
        '"' + ($_ -replace '(\\*)"', '$1$1\"' -replace '(\\+)$', '$1$1') + '"'
    }) -join ' '
    $start.UseShellExecute = $false
    $start.CreateNoWindow = $true
    $start.RedirectStandardOutput = $true
    $start.RedirectStandardError = $true
    $process = [Diagnostics.Process]::Start($start)
    try {
        $output = $process.StandardOutput.ReadToEndAsync()
        $errors = $process.StandardError.ReadToEndAsync()
        if (!$process.WaitForExit(1000 * $Timeout)) {
            $process.Kill()
            throw "The platform tool timed out after $Timeout seconds."
        }
        if ($process.ExitCode -ne 0) {
            # Platform tools can put identifiers or Android service details in their error output.
            throw "The platform tool reported exit code $($process.ExitCode)."
        }
        return ($output.Result + "`n" + $errors.Result).Trim()
    } finally {
        $process.Dispose()
    }
}

function Invoke-DsuAdb([string[]]$Arguments, [int]$Timeout = 30) {
    if ($Serial -cnotmatch '^[a-zA-Z0-9_-]{1,80}$') {
        throw 'Supply the USB Android device with -Serial or ANDROID_SERIAL.'
    }
    Invoke-DsuTool $DsuAdb (@('-s', $Serial) + $Arguments) $Timeout
}

function Invoke-DsuAndroid([string]$Command, [int]$Timeout = 30) {
    if ($Command.Contains("'")) { throw 'Invalid Android command.' }
    Invoke-DsuAdb @('shell', "su -c '$Command'") $Timeout
}

function Get-DsuStatus {
    $text = Invoke-DsuAndroid 'gsi_tool status' 60
    $lines = @($text -split "`r?`n" | ForEach-Object { $_.Trim() } | Where-Object { $_ })
    $slots = @($lines | Where-Object { $_ -match '^\[\d+\]\s+' })
    $images = @($lines | Where-Object { $_ -match '^installed:\s+' } | ForEach-Object { $_ -replace '^installed:\s+', '' })
    return @{
        Normal = ($lines -contains 'normal' -and $slots.Count -eq 0 -and $images.Count -eq 0)
        Installed = ($lines -contains 'installed')
        Disabled = ($lines -contains 'disabled')
        Enabled = ($lines -contains 'enabled')
        Running = ($lines -contains 'running')
        Single = ($slots.Count -eq 1 -and $slots[0] -match '^\[0\]\s+dsu(?:\s|$)' -and
            'system_gsi' -in $images -and 'userdata_gsi' -in $images -and $images.Count -eq 2)
    }
}

function Assert-DsuAndroid {
    if ((Invoke-DsuAdb @('shell', 'getprop', 'ro.product.device')) -cne 'munch') {
        throw 'Android must be running on the selected POCO F4.'
    }
    if ((Invoke-DsuAndroid 'id -u') -ne '0') {
        throw 'Allow USB Shell root in KernelSU and try again.'
    }
    $null = Invoke-DsuAndroid 'test -x /system/bin/gsi_tool'
    if ((Invoke-DsuAndroid 'pidof gsi_tool; true')) {
        throw 'A DSU operation is already running in Android.'
    }
}

function Assert-DsuInstalled($State, [switch]$AllowEnabled) {
    if ($State.Running -or !$State.Installed -or !$State.Single -or
        (!$State.Disabled -and !($AllowEnabled -and $State.Enabled))) {
        throw 'Expected a single installed dsu slot containing system_gsi and userdata_gsi, with Android boot disabled.'
    }
}

function Get-DsuImageSizes {
    # Count the numbered payload pieces when libfiemap uses a split image header.
    $cmd = "for n in system_gsi userdata_gsi; do b=$DsuDataDir/`$n.img; " +
        'test -f "$b" || exit 1; set -- "$b".*; if [ ! -f "$1" ]; then set -- "$b"; fi; ' +
        'for f in "$@"; do stat -c "%s %n" "$f" || exit 1; done; done'
    $sizes = @{ system_gsi = [int64]0; userdata_gsi = [int64]0 }
    foreach ($line in ((Invoke-DsuAndroid $cmd 60) -split "`r?`n")) {
        if ($line -notmatch '^(\d+)\s+/data/gsi/dsu/dsu/(system_gsi|userdata_gsi)\.img(?:\.\d+)?$') {
            throw 'Could not read the sizes of both Android DSU images.'
        }
        $sizes[$Matches[2]] += [int64]$Matches[1]
    }
    if ($sizes.system_gsi -ne $DsuSystemBytes -or $sizes.userdata_gsi -notin @(2GB, 16GB, 32GB, 48GB)) {
        throw 'The installed images do not have the Munch kit DSU sizes.'
    }
    return $sizes
}

function Get-DsuBinding {
    $device = Invoke-DsuAndroid 'p=$(readlink -f /dev/block/by-name/userdata || readlink -f /dev/block/bootdevice/by-name/userdata); test -b "$p" && basename "$p"'
    if ($device -cnotmatch '^(sd[a-z]\d{1,5}|userdata)$') {
        throw 'Android did not resolve userdata to an expected UFS partition.'
    }
    $hashLine = Invoke-DsuAndroid "sha256sum $DsuMapFile"
    if ($hashLine -cnotmatch ('^([a-f0-9]{64})\s+' + [regex]::Escape($DsuMapFile) + '$')) {
        throw 'Could not fingerprint the installed DSU mapping in Android.'
    }
    return @($Matches[1].Substring(0, 32), $device)
}

function Confirm-Dsu([string]$Word) {
    if ((Read-Host "Type $Word to continue") -cne $Word) { throw 'Cancelled.' }
}

function Get-DsuLocalSize {
    $size = (Get-Item -LiteralPath $DsuImage).Length
    if ($size -lt 4096 -or $size -ge $DsuSystemBytes -or $size % 4096) {
        throw 'system.apfs must be an aligned APFS image smaller than 4 GiB.'
    }
    $first = New-Object byte[] 4096
    $stream = [IO.File]::OpenRead($DsuImage)
    try {
        if ($stream.Read($first, 0, $first.Length) -ne $first.Length -or [Text.Encoding]::ASCII.GetString($first, 32, 4) -ne 'NXSB') {
            throw 'system.apfs does not have an APFS container header.'
        }
        $block = [BitConverter]::ToUInt32($first, 36)
        $count = [BitConverter]::ToUInt64($first, 40)
        if ($block -lt 4096 -or $block -gt 65536 -or ($block -band ($block - 1)) -ne 0 -or
            $size % $block -ne 0 -or $count -ne $size / $block) {
            throw 'system.apfs length differs from the APFS container geometry.'
        }
    } finally {
        $stream.Dispose()
    }
    return $size
}

function Get-DsuFastbootDevice {
    $list = Invoke-DsuTool $DsuFastboot @('devices')
    $matchesInList = [regex]::Matches($list, '(?m)^([A-Za-z0-9_-]+)\s+fastboot\s*$')
    if ($matchesInList.Count -eq 0) { return '' }
    if ($matchesInList.Count -ne 1) { throw 'Connect only the selected Munch phone.' }
    return $matchesInList[0].Groups[1].Value
}

function Invoke-DsuFastboot([string]$Target, [string[]]$Arguments, [int]$Timeout = 30) {
    $targetList = @('-s', $Target) + $Arguments
    Invoke-DsuTool $DsuFastboot $targetList $Timeout
}

function Wait-DsuFastboot([string]$Product, [int]$Timeout) {
    $timer = [Diagnostics.Stopwatch]::StartNew()
    do {
        $target = Get-DsuFastbootDevice
        if ($target) {
            try { $productReply = Invoke-DsuFastboot $target @('getvar', 'product') 5 } catch { $productReply = '' }
            if ($productReply -match "(?m)\bproduct:\s*$Product\s*$") { return $target }
        }
        Start-Sleep -Seconds 1
    } while ($timer.Elapsed.TotalSeconds -lt $Timeout)
    throw "The selected phone did not enter $Product mode."
}

function Assert-DsuVerify([string]$Target) {
    $expected = (Get-FileHash -Algorithm SHA256 -LiteralPath $DsuImage).Hash
    $verify = Invoke-DsuFastboot $Target @('oem', 'verify') 180
    $a = [regex]::Match($verify, '(?m)\bsha256-0 ([0-9a-f]{32})\b')
    $b = [regex]::Match($verify, '(?m)\bsha256-1 ([0-9a-f]{32})\b')
    if (!$a.Success -or !$b.Success -or ($a.Groups[1].Value + $b.Groups[1].Value) -ne $expected) {
        throw 'Resident image SHA-256 differs from the kit system.apfs.'
    }
    Write-Host 'Resident SHA-256 matches system.apfs.'
}
