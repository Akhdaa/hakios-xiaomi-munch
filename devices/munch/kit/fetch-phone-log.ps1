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
param([int]$Boots = 2, [string]$Phone = '')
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

if ($Phone) {
    $hosts = @($Phone)
    Write-Host "Connecting to $Phone"
} else {
    $route = Get-NetRoute -DestinationPrefix '0.0.0.0/0' -ErrorAction SilentlyContinue |
        Sort-Object { $_.RouteMetric + $_.InterfaceMetric } | Select-Object -First 1
    $addr = if ($route) {
        Get-NetIPAddress -InterfaceIndex $route.InterfaceIndex -AddressFamily IPv4 -ErrorAction SilentlyContinue |
            Where-Object { $_.IPAddress -notmatch '^(127\.|169\.254\.)' } | Select-Object -First 1
    }
    if (!$addr) { Write-Host "No local network address on this PC (give the phone's with -Phone IP)." -ForegroundColor Yellow; exit 1 }
    $prefix = $addr.IPAddress.Substring(0, $addr.IPAddress.LastIndexOf('.') + 1)
    $hosts = @(1..254 | ForEach-Object { "$prefix$_" } | Where-Object { $_ -ne $addr.IPAddress })
    Write-Host "Looking for the phone in ${prefix}0/24..."
}
$clock = [Diagnostics.Stopwatch]::StartNew()
$found = Find-AppsPhone $hosts $token $clock 5000
if (!$found) {
    Write-Host 'The phone was not found or refused the token. Is iOS running and on the same Wi-Fi? Did the phone reboot since start.bat?' -ForegroundColor Yellow
    exit 1
}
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
