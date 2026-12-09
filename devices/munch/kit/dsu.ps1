# SPDX-License-Identifier: MIT
# Based on xiongnemo/hakios-alioth 624d7d2 and 9fa7025 devices/redmi-k40/kit/package/dsu.ps1.
param(
    [Parameter(Mandatory=$true)][ValidateSet('install', 'status', 'remove', 'reset-data', 'update')][string]$Command,
    [ValidateSet(16, 32, 48)][int]$DataGiB = 16,
    [switch]$SystemOnly,
    [switch]$Apply,
    [switch]$DryRun,
    [string]$Serial = $env:ANDROID_SERIAL
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'dsu-common.ps1')

function Install-Dsu([int64]$Size, [int64]$Data) {
    $df = Invoke-DsuAdb @('shell', 'df', '-k', '/data')
    $last = ($df -split "`r?`n")[-1].Trim() -split '\s+'
    if ($last.Count -lt 6 -or $last[-3] -notmatch '^\d+$') { throw 'Cannot determine free space on /data.' }
    $free = [int64]$last[-3] * 1KB
    $super = [int64]0
    if ((Invoke-DsuAdb @('shell', 'getprop', 'ro.virtual_ab.enabled')) -eq 'true') {
        $super = [int64](Invoke-DsuAndroid 'blockdev --getsize64 /dev/block/by-name/super || blockdev --getsize64 /dev/block/bootdevice/by-name/super')
        if ($super -le 0) { throw 'Cannot determine Android Virtual A/B space.' }
    }
    $need = $DsuSystemBytes + $Data + $Size + $super + $DsuKeepFree
    if ($free -lt $need) { throw "Need $need bytes free on /data before installing with these sizes." }

    Confirm-Dsu 'INSTALL'
    if (!(Get-DsuStatus).Normal) { throw 'DSU state changed; install stopped.' }
    $work = '/data/local/tmp/hakios-dsu-install'
    $image = "$work/system.apfs"
    $scriptPath = "$work/install.sh"
    $resultPath = "$work/result"
    $local = [IO.Path]::GetTempFileName()
    $owned = $false
    $launched = $false
    try {
        $null = Invoke-DsuAdb @('shell', "umask 077; mkdir $work")
        $owned = $true
        $null = Invoke-DsuAdb @('push', $DsuImage, $image) 1800
        $expected = (Get-FileHash -LiteralPath $DsuImage -Algorithm SHA256).Hash
        $received = Invoke-DsuAdb @('shell', "sha256sum $image") 600
        if ($received -notmatch ('^' + $expected + '\s+')) { throw 'Android temporary copy checksum differs.' }
        $script = @'
#!/system/bin/sh
if [ "$1" != child ]; then
    nohup sh @SCRIPT@ child </dev/null >/dev/null 2>&1 &
    exit 0
fi
# Send the unpadded file and exactly enough zeros to reach the requested size.
{ cat @IMAGE@ && head -c @PAD@ /dev/zero; } |
    gsi_tool install --gsi-size @SYSTEM@ --userdata-size @DATA@ --no-reboot >/dev/null 2>&1
installed=$?
gsi_tool disable >/dev/null 2>&1
disabled=$?
rm -f @IMAGE@
if [ "$installed" -ne 0 ]; then
    gsi_tool cancel >/dev/null 2>&1
    gsi_tool wipe >/dev/null 2>&1
fi
printf "%s %s\n" "$installed" "$disabled" > @RESULT@
'@
        $values = @{
            '@SCRIPT@' = $scriptPath; '@IMAGE@' = $image; '@RESULT@' = $resultPath
            '@PAD@' = [string]($DsuSystemBytes - $Size)
            '@SYSTEM@' = [string]$DsuSystemBytes; '@DATA@' = [string]$Data
        }
        foreach ($key in $values.Keys) { $script = $script.Replace($key, $values[$key]) }
        [IO.File]::WriteAllText($local, ($script -replace "`r`n", "`n"), [Text.Encoding]::ASCII)
        $null = Invoke-DsuAdb @('push', $local, $scriptPath)
        $launched = $true
        $null = Invoke-DsuAndroid "sh $scriptPath"
        Write-Host 'Installing and disabling Android DSU boot. This can take several minutes.'
        $timer = [Diagnostics.Stopwatch]::StartNew()
        do {
            Start-Sleep -Seconds 5
            try { $result = Invoke-DsuAndroid "if test -s $resultPath; then cat $resultPath; fi" } catch { $result = '' }
        } while (!$result -and $timer.Elapsed.TotalMinutes -lt 25)
        if (!$result) { throw 'Install result unavailable. Reconnect to Android and check DSU status before rebooting.' }
        $launched = $false
        if ($result -ne '0 0') { throw 'Install or disable failed. Check DSU status before rebooting.' }
        Assert-DsuInstalled (Get-DsuStatus)
        $null = Get-DsuImageSizes
        Write-Host 'DSU installed and disabled for Android boot.'
    } finally {
        Remove-Item -LiteralPath $local -Force -ErrorAction SilentlyContinue
        if ($owned -and !$launched) {
            try { $null = Invoke-DsuAndroid "rm -f $image $scriptPath $resultPath; rmdir $work" } catch { }
        }
    }
}

try {
    if ($Command -eq 'update') {
        & (Join-Path $PSScriptRoot 'boot-ios.ps1') -UpdateDsu -Serial $Serial -Apply:$Apply -DryRun:$DryRun
        exit $LASTEXITCODE
    }
    $dataSize = if ($SystemOnly) { [int64]2GB } else { [int64]$DataGiB * 1GB }
    if ($DryRun -or (!$Apply -and $Command -ne 'status')) {
        switch ($Command) {
            'status' { Write-Host 'PLAN: read gsi_tool status and DSU image lengths in Android.' }
            'install' {
                $copy = Get-Item -LiteralPath $DsuImage -ErrorAction SilentlyContinue
                $copySize = if ($copy) { $copy.Length } else { 'the length of the package system.apfs' }
                Write-Host "PLAN: /data/local/tmp/hakios-dsu-install/system.apfs offset 0 length $copySize."
                Write-Host "PLAN: system_gsi offset 0 length $DsuSystemBytes; userdata_gsi offset 0 length $dataSize."
                Write-Host 'Android gsid allocates the files and updates /metadata/gsi/dsu/dsu. Keep 10 GiB free after installation.'
            }
            'remove' { Write-Host 'PLAN: gsi_tool wipe removes both DSU images in full and their Android DSU metadata.' }
            'reset-data' { Write-Host 'PLAN: gsi_tool wipe-data zeroes the first 4096 bytes of userdata_gsi (offset 0).' }
        }
        exit 0
    }

    Assert-DsuAndroid
    $state = Get-DsuStatus
    switch ($Command) {
        'status' {
            if ($state.Normal) { Write-Host 'No DSU is installed.'; break }
            if ($state.Running) { Write-Host 'Android is running a DSU. Reboot into regular Android before using the kit.'; break }
            if ($state.Enabled) { Write-Host 'DSU is enabled for an Android boot. Disable it before rebooting.' }
            Assert-DsuInstalled $state -AllowEnabled
            $sizes = Get-DsuImageSizes
            Write-Host "system_gsi: $($sizes.system_gsi) bytes; userdata_gsi: $($sizes.userdata_gsi) bytes."
            if ($state.Disabled) { Write-Host 'DSU is disabled for Android boot.' }
        }
        'install' {
            if (!$state.Normal) { throw 'Install requires an empty Android DSU slot.' }
            $size = Get-DsuLocalSize
            Write-Host "Temporary Android copy: /data/local/tmp/hakios-dsu-install/system.apfs offset 0 length $size."
            Write-Host "system_gsi offset 0 length $DsuSystemBytes; userdata_gsi offset 0 length $dataSize."
            Write-Host 'Android allocates both DSU files and writes their metadata. The images are plaintext on storage.'
            Install-Dsu $size $dataSize
        }
        'remove' {
            Assert-DsuInstalled $state -AllowEnabled
            $sizes = Get-DsuImageSizes
            Write-Host "Remove system_gsi offset 0 length $($sizes.system_gsi) and userdata_gsi offset 0 length $($sizes.userdata_gsi)."
            Write-Host 'Android removes both pinned files and the DSU metadata. Saved iOS data will be lost.'
            $binding = Get-DsuBinding
            Confirm-Dsu 'REMOVE'
            Assert-DsuInstalled (Get-DsuStatus) -AllowEnabled
            if (Compare-Object $binding (Get-DsuBinding)) { throw 'DSU map changed; remove stopped.' }
            $null = Invoke-DsuAndroid 'gsi_tool wipe' 300
            if (!(Get-DsuStatus).Normal) { throw 'Check Android DSU status before rebooting.' }
            Write-Host 'DSU removed.'
        }
        'reset-data' {
            Assert-DsuInstalled $state
            if ((Get-DsuImageSizes).userdata_gsi -lt $DsuMinimumData) { throw 'This DSU has no iOS data area.' }
            Write-Host 'userdata_gsi offset 0 length 4096: Android zeroes the claim marker.'
            Write-Host 'The next keep-data boot creates a fresh volume. Previous iOS data may remain recoverable from storage.'
            $binding = Get-DsuBinding
            Confirm-Dsu 'RESET'
            Assert-DsuInstalled (Get-DsuStatus)
            if (Compare-Object $binding (Get-DsuBinding)) { throw 'DSU map changed; reset stopped.' }
            $null = Invoke-DsuAndroid 'gsi_tool wipe-data' 300
            Write-Host 'DSU data reset requested.'
        }
    }
    exit 0
} catch {
    Write-Host ("DSU stopped. " + $_.Exception.Message) -ForegroundColor Red
    exit 1
}
