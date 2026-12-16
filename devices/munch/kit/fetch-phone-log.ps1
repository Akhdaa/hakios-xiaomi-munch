# SPDX-License-Identifier: MIT
# Based on xiongnemo/hakios-alioth 6753306 (fetch-phone-log.ps1).
#
# Fetch the phone's whole console log (the kernel's lines and every program's) over the local network while iOS is
# running, as logs\phone-console-<time>.zip. get-log.bat brings back the loader's copy after a run: only its first
# 256 KB and last 1 MB. On munch, logsave keeps the console on every boot (RAM data volume), so this works on a
# normal start.bat boot too, as long as iOS is still running.
#
# Needs: the PC and the phone on the same network (the same /24), and session-token.txt, which start.bat writes at
# every boot (a reboot of the phone makes a new one: boot again with start.bat).
# The log holds things such as your Wi-Fi network's name: look before you share it.
#
# usage: fetch-phone-log.bat [-Boots N] [-Phone IP]   (N: the newest N boots, default 2; -Phone: skip the /24 search)
# The address the phone was last found at is kept in phone-ip.txt and tried first. When the phone is not found it
# says why: the PC on another network than the phone was, the phone answering but refusing the token (it rebooted
# since start.bat), or nothing answering.
param([int]$Boots = 2, [string]$Phone = '', [string]$UsbHint = '')
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'apps-push.ps1')

function Read-RawLine($Stream) {
    # Byte by byte: a buffered reader would take the zip's first bytes with it.
    $bytes = [Collections.Generic.List[byte]]::new()
    while (($b = $Stream.ReadByte()) -ge 0) {
        if ($b -eq 10) { break }
        $bytes.Add([byte]$b)
    }
    if ($b -lt 0 -and $bytes.Count -eq 0) { return $null }
    [Text.Encoding]::UTF8.GetString($bytes.ToArray()).TrimEnd("`r")
}

$tokenFile = Join-Path $PSScriptRoot 'session-token.txt'
if (!(Test-Path -LiteralPath $tokenFile -PathType Leaf)) {
    Write-Host 'No session-token.txt: start iOS with start.bat first (this package writes it at every boot).' -ForegroundColor Yellow
    exit 1
}
$token = (Get-Content -LiteralPath $tokenFile -TotalCount 1).Trim()
if ($token -cnotmatch '^[0-9a-f]{32}$') { Write-Host 'session-token.txt is not a session token.' -ForegroundColor Yellow; exit 1 }

# Which of HOSTS answer as the phone's apps service at all (its greeting), whatever the token: to tell a phone that
# rebooted (it answers, the token is old) from one that is not there.
function Find-AppsGreeting($Hosts, [int]$TimeoutMs = 2500) {
    $tries = @(foreach ($address in $Hosts) {
        $client = [Net.Sockets.TcpClient]::new()
        try { @{ Address = $address; Client = $client; Task = $client.ConnectAsync($address, 48620) } } catch { $client.Dispose() }
    })
    try {
        if ($tries.Count) { try { [void][Threading.Tasks.Task]::WaitAll([Threading.Tasks.Task[]]@($tries | ForEach-Object { $_.Task }), $TimeoutMs) } catch { } }
        foreach ($t in $tries) {
            if ($t.Task.Status -ne 'RanToCompletion') { continue }
            try {
                $t.Client.ReceiveTimeout = 1500
                $r = [IO.StreamReader]::new($t.Client.GetStream(), [Text.Encoding]::UTF8, $false, 256, $true)
                if ($r.ReadLine() -eq 'hakios-apps 1') { $t.Address }
            } catch { }
        }
    } finally { foreach ($t in $tries) { $t.Client.Dispose() } }
}

$ipFile = Join-Path $PSScriptRoot 'phone-ip.txt'
$last = ''
if (Test-Path -LiteralPath $ipFile -PathType Leaf) {
    $last = "$(Get-Content -LiteralPath $ipFile -TotalCount 1)".Trim()
    if ($last -notmatch '^\d{1,3}(\.\d{1,3}){3}$') { $last = '' }
}
$route = Get-NetRoute -DestinationPrefix '0.0.0.0/0' -ErrorAction SilentlyContinue |
    Sort-Object { $_.RouteMetric + $_.InterfaceMetric } | Select-Object -First 1
$addr = if ($route) {
    Get-NetIPAddress -InterfaceIndex $route.InterfaceIndex -AddressFamily IPv4 -ErrorAction SilentlyContinue |
        Where-Object { $_.IPAddress -notmatch '^(127\.|169\.254\.)' } | Select-Object -First 1
}
$prefix = if ($addr) { $addr.IPAddress.Substring(0, $addr.IPAddress.LastIndexOf('.') + 1) } else { '' }

$clock = [Diagnostics.Stopwatch]::StartNew()
$found = $null
if ($Phone) {
    $hosts = @($Phone)
    Write-Host "Connecting to $Phone"
    $found = Find-AppsPhone $hosts $token $clock 5000
} elseif ($UsbHint) {
    $found = Find-AppsPhone @($UsbHint) $token $clock 3000
}
if (!$Phone -and !$found) {
    if (!$addr) {
        Write-Host 'This PC has no local network address: connect it to the same Wi-Fi as the phone (or give the phone''s with -Phone IP).' -ForegroundColor Yellow
        exit 1
    }
    $hosts = @(1..254 | ForEach-Object { "$prefix$_" } | Where-Object { $_ -ne $addr.IPAddress })
    if ($last -and $last -ne $UsbHint -and $last.StartsWith($prefix)) {
        Write-Host "Trying the phone's last address, $last..."
        $clock.Restart()
        $found = Find-AppsPhone @($last) $token $clock 3000
    }
    if (!$found) {
        Write-Host "Looking for the phone in ${prefix}0/24..."
        $clock = [Diagnostics.Stopwatch]::StartNew()
        $found = Find-AppsPhone $hosts $token $clock 5000
    }
}
if (!$found) {
    $answered = @(Find-AppsGreeting $hosts)
    if ($answered.Count) {
        Write-Host ("The phone answered at {0} but refused the session token: it rebooted since start.bat. Boot it again with start.bat;" -f ($answered -join ', ')) -ForegroundColor Yellow
        Write-Host 'or, if iOS ended and it is back in the loader, connect it by USB and use get-log.bat.' -ForegroundColor Yellow
    } elseif (!$Phone -and $last -and !$last.StartsWith($prefix)) {
        Write-Host ("Nothing answered in {0}0/24. The phone was last at {1}: this PC is on another network now. Connect the PC to the phone's Wi-Fi." -f $prefix, $last) -ForegroundColor Yellow
    } else {
        Write-Host 'Nothing answered. Is iOS running (not in the loader, not rebooted to Android), on Wi-Fi and not in Airplane Mode,' -ForegroundColor Yellow
        Write-Host 'and is the PC on the same Wi-Fi? (Some routers keep devices apart: "AP isolation" or a guest network.)' -ForegroundColor Yellow
    }
    exit 1
}
try {
    $seen = $found.Client.Client.RemoteEndPoint.Address.ToString()
    if ($seen -ne $last) { Set-Content -LiteralPath $ipFile -Value $seen -Encoding ascii }
    Write-Host "Found the phone at $seen"
} catch { }
$found.Reader.Dispose()       # nothing follows OK until LOGS: the raw stream from here on
$client = $found.Client
$stream = $found.Stream
$code = 1
try {
    $client.ReceiveTimeout = 600000
    $client.SendTimeout = 600000
    Send-AppsLine $stream "LOGS $Boots"
    $size = -1
    while ($null -ne ($line = Read-RawLine $stream)) {
        if ($line -match '^ZIP (\d+)$') { $size = [long]$Matches[1]; break }
        if ($line -like 'DONE *') { break }
        Write-Host "  $($line.TrimStart('|', ' '))" -ForegroundColor DarkGray
    }
    if ($size -lt 0) { throw 'the phone has no console logs to send (its reason is above)' }
    $dir = Join-Path $PSScriptRoot 'logs'
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
    $target = Join-Path $dir ('phone-console-{0}.zip' -f (Get-Date -Format 'yyyyMMdd-HHmmss'))
    $out = [IO.File]::Create("$target.part")
    try {
        $buffer = New-Object byte[] 65536
        $left = $size
        while ($left -gt 0) {
            $n = $stream.Read($buffer, 0, [int][Math]::Min([long]$buffer.Length, $left))
            if ($n -le 0) { throw 'the connection closed in the middle of the transfer' }
            $out.Write($buffer, 0, $n)
            $left -= $n
        }
    } finally { $out.Dispose() }
    Move-Item -LiteralPath "$target.part" -Destination $target -Force
    Send-AppsLine $stream 'END'
    Write-Host ('Saved logs\{0} ({1:N1} MB). It may hold your Wi-Fi network name and similar: look before you share it.' -f
        (Split-Path -Leaf $target), ($size / 1MB)) -ForegroundColor Green
    $code = 0
} catch {
    Write-Host "Not fetched: $($_.Exception.Message)" -ForegroundColor Yellow
} finally { $client.Dispose() }
exit $code
