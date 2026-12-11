# SPDX-License-Identifier: MIT
# Based on xiongnemo/hakios-alioth bcd1819, 6753306 and 82b96e5 (Windows IPA push, XNUP command line, package settings).

function New-AppsPush {
    param([string]$Root)

    $dir = Join-Path $Root 'apps'
    $files = @(Get-ChildItem -LiteralPath $dir -Filter '*.ipa' -File -ErrorAction SilentlyContinue |
        Where-Object { $_.Extension -ieq '.ipa' } | Sort-Object Length, Name)
    $bytes = New-Object byte[] 16
    $random = [Security.Cryptography.RandomNumberGenerator]::Create()
    try { $random.GetBytes($bytes) } finally { $random.Dispose() }
    @{ Files = $files; Token = [BitConverter]::ToString($bytes).Replace('-', '').ToLowerInvariant() }
}

function Hide-KitBootSecrets([string]$Text) {
    $Text -replace '(?i)(?<!\S)(apps_token|wifi_mac)=\S*', '$1=<hidden>' -replace ' {2,}', ' '
}

# settings.txt (made by assemble, changed later with settings.bat): boot-args put on the kernel's line at every start,
# KEY=VALUE separated by spaces or lines, # starts a comment; a key there replaces the package's own value of it, and
# the last of a key in the file counts. The launcher sets epoch and apps_token itself; storage and passcode modes are
# chosen by the launcher's own switches (DSU, keep-data), never here.
function Read-KitSettings([string]$Root) {
    $file = Join-Path $Root 'settings.txt'
    $out = [Collections.Generic.List[string]]::new()
    if (!(Test-Path -LiteralPath $file -PathType Leaf)) { return ,$out.ToArray() }
    foreach ($raw in [IO.File]::ReadAllLines($file, [Text.Encoding]::UTF8)) {
        $text = ($raw -replace '#.*$', '').Trim()
        foreach ($word in ($text -split '\s+' | Where-Object { $_ })) {
            if ($word -cnotmatch '^[A-Za-z0-9_.]+=[\x21-\x7e]*$') {
                Write-Host "settings.txt: '$word' is not KEY=VALUE (letters, digits and signs, no spaces): not used" -ForegroundColor Yellow
                continue
            }
            $key = ($word -split '=', 2)[0]
            if ($key -match '^(?:epoch|apps_token|apps_url|wifi_mac|dsu_\w+|ufs(?:_\w+)?|root_apfs|var_store|var_hfs(?:_new)?|rd|munch_passcode)$') {
                Write-Host "settings.txt: $key is set by the launcher itself: not used" -ForegroundColor Yellow
                continue
            }
            for ($i = $out.Count - 1; $i -ge 0; $i--) { if (($out[$i] -split '=', 2)[0] -ceq $key) { $out.RemoveAt($i) } }
            $out.Add($word)
        }
    }
    return ,$out.ToArray()
}

function Update-KitPayload {
    param([byte[]]$Bytes, [string]$AppsToken, [switch]$Dsu, [int]$DataMode, [string[]]$BootSettings = @())

    if ($Bytes.Length -lt 32 -or $Bytes.Length -gt 63MB -or
        [BitConverter]::ToUInt32($Bytes, 0) -ne 0x50554e58 -or
        [BitConverter]::ToUInt32($Bytes, 4) -ne $Bytes.Length - 8) {
        throw 'Invalid XNUP payload.'
    }
    if ($AppsToken -and $AppsToken -cnotmatch '^[0-9a-f]{32}$') { throw 'Invalid apps session token.' }

    $out = New-Object IO.MemoryStream
    $seen = @{}
    $settings = ''
    $versionLength = 0
    try {
        $out.Write($Bytes, 0, 8)
        for ($at = 8; $at + 24 -le $Bytes.Length;) {
            $name = [Text.Encoding]::ASCII.GetString($Bytes, $at, 16).TrimEnd([char]0)
            if (!$name) { break }
            $len = [BitConverter]::ToUInt32($Bytes, $at + 16)
            $pad = [long]([Math]::Ceiling($len / 16.0) * 16)
            if ($seen.ContainsKey($name) -or $len -eq 0 -or $pad -gt $Bytes.Length - $at - 24 -or
                ($Dsu -and $name -notin @('kernel', 'ramdisk', 'cmdline', 'kernel.ver'))) {
                throw 'Invalid XNUP payload entries.'
            }
            $seen[$name] = $true
            if ($name -eq 'kernel.ver') { $versionLength = $len - 1 }
            if ($name -ne 'cmdline') {
                $out.Write($Bytes, $at, 24 + $pad)
            } else {
                if ($Bytes[$at + 23 + $len] -ne 0) { throw 'Invalid XNUP command line.' }
                $settings = [Text.Encoding]::ASCII.GetString($Bytes, $at + 24, $len - 1)
                if ($Dsu) {
                    if ($settings -match '(?:^|\s)(?:dsu_\w+|ufs(?:_\w+)?|root_apfs|var_store|var_hfs(?:_new)?|rd)=' -or
                        ($DataMode -and $settings -match '(?:^|\s)(?:munch_passcode|usb|usb_gadget|otg|usbmsc)=[1-9]')) {
                        throw 'The payload already selects a storage, USB or passcode mode incompatible with DSU.'
                    }
                    $epoch = [DateTimeOffset]::UtcNow.ToUnixTimeSeconds()
                    $settings = $settings -replace '(?<!\S)epoch=\d+(?=\s|$)', "epoch=$epoch"
                    if ($DataMode -eq 1) { $settings = 'dsu_data=1 dsu_newfs=1 ' + $settings }
                    if ($DataMode -eq 2) { $settings = 'dsu_data=2 ' + $settings }
                }
                $settings = ($settings -replace '(?<!\S)(?:apps_token|apps_url)=\S*', '').TrimEnd()
                foreach ($word in $BootSettings) {
                    # The kernel takes a key's first value: the package's own one goes, the setting's comes at the end.
                    $key = ($word -split '=', 2)[0]
                    if ($Dsu -and $DataMode -and $word -match '^(?:usb|usb_gadget|otg|usbmsc)=[1-9]') {
                        throw "settings.txt: $word cannot be used with DSU data."
                    }
                    $settings = ([regex]::Replace($settings, '(?<!\S)' + [regex]::Escape($key) + '=\S*', '') -replace '\s+', ' ').Trim()
                    $settings = "$settings $word".Trim()
                }
                if ($AppsToken) {
                    # The loader prints its fixed 607-byte boot_args copy. Keep the token in the
                    # extended /chosen line read by kern.bootargs, beyond that diagnostic copy.
                    $settings = $settings.PadRight([Math]::Max(607, $settings.Length + 1)) + "apps_token=$AppsToken"
                }
                $entry = [Text.Encoding]::ASCII.GetBytes($settings + [char]0)
                $out.Write($Bytes, $at, 16)
                $length = [BitConverter]::GetBytes([uint32]$entry.Length)
                $out.Write($length, 0, 4)
                $out.Write((New-Object byte[] 4), 0, 4)
                $out.Write($entry, 0, $entry.Length)
                for ($i = $entry.Length; $i % 16; $i++) { $out.WriteByte(0) }
            }
            $at += 24 + $pad
        }
        if (!$seen.kernel -or !$seen.ramdisk -or !$seen.cmdline -or
            $at -ne $Bytes.Length - 24 -or [BitConverter]::ToUInt32($Bytes, $at + 16) -ne 0 -or
            $out.Length + 24 -gt 63MB) {
            throw 'The boot needs a kernel, a small ramdisk and a command line.'
        }
        if ($Dsu -and $settings.Length -gt 703) { throw 'The boot arguments exceed the DSU handoff budget.' }
        if (($AppsToken -or $BootSettings.Count) -and 160 + $versionLength + $settings.Length -gt 1022) {
            throw 'The boot arguments exceed the loader handoff budget: remove some of settings.txt.'
        }
        if ($settings -match '(?<!\S)munch_cell=1(?=\s|$)') {
            # kern.bootargs shows user space the cellular profile after the line while there is room
            # (pexpert/gen/bootargs.c): the arguments user space reads have to fit in it.
            $shown = ($settings -replace '\s+', ' ').Trim()
            foreach ($word in @('munch_modem=7', 'munch_modem_sim=1', 'munch_commcenter=1', 'munch_modem_data=1',
                    'munch_modem_sms=1', 'munch_modem_voice=1', 'munch_modem_impl=2', 'baseband=1', 'airplane=1', 'munch_cell_page=0')) {
                $key = ($word -split '=', 2)[0]
                if ($shown -notmatch ('(?<!\S)' + [regex]::Escape($key) + '=')) { $shown += " $word" }
            }
            if (160 + $versionLength + $shown.Length -gt 1022) {
                throw 'munch_cell=1 needs room on the boot line for its profile: remove some of settings.txt.'
            }
        }

        $out.Write((New-Object byte[] 24), 0, 24)
        $payload = $out.ToArray()
        [BitConverter]::GetBytes([uint32]($payload.Length - 8)).CopyTo($payload, 4)
        @{ Bytes = $payload; CommandLine = $settings }
    } finally {
        $out.Dispose()
    }
}

function Send-AppsLine($Stream, [string]$Line) {
    $bytes = [Text.Encoding]::UTF8.GetBytes($Line + "`n")
    $Stream.Write($bytes, 0, $bytes.Length)
}

function Find-AppsPhone($Hosts, [string]$Token, [Diagnostics.Stopwatch]$Clock, [int]$TimeoutMs) {
    $tries = [Collections.Generic.List[object]]::new()
    $phone = $null
    try {
        foreach ($address in $Hosts) {
            $client = [Net.Sockets.TcpClient]::new()
            try {
                $tries.Add(@{ Client = $client; Task = $client.ConnectAsync($address, 48620) })
            } catch {
                $client.Dispose()
            }
        }
        $remaining = $TimeoutMs - $Clock.ElapsedMilliseconds
        if (!$tries.Count -or $remaining -le 0) { return }
        try {
            $tasks = [Threading.Tasks.Task[]]@($tries | ForEach-Object { $_.Task })
            [void][Threading.Tasks.Task]::WaitAll($tasks, [int][Math]::Min(1500, $remaining))
        } catch { }

        foreach ($attempt in $tries) {
            $remaining = $TimeoutMs - $Clock.ElapsedMilliseconds
            if ($remaining -le 0) { break }
            if ($attempt.Task.Status -ne 'RanToCompletion') { continue }
            $client = $attempt.Client
            $reader = $null
            try {
                $client.ReceiveTimeout = [int][Math]::Min(1500, $remaining)
                $client.SendTimeout = $client.ReceiveTimeout
                $stream = $client.GetStream()
                $reader = [IO.StreamReader]::new($stream, [Text.Encoding]::UTF8, $false, 4096, $true)
                if ($reader.ReadLine() -ne 'hakios-apps 1') { continue }
                $remaining = $TimeoutMs - $Clock.ElapsedMilliseconds
                if ($remaining -le 0) { break }
                $client.ReceiveTimeout = [int][Math]::Min(1500, $remaining)
                Send-AppsLine $stream "TOKEN $Token"
                if ($reader.ReadLine() -ne 'OK') { continue }
                $phone = @{ Client = $client; Stream = $stream; Reader = $reader }
                return $phone
            } catch {
                # Try the other addresses if this connection closed or timed out.
            } finally {
                if (!$phone -and $reader) { $reader.Dispose() }
            }
        }
    } finally {
        foreach ($attempt in $tries) {
            if (!$phone -or $attempt.Client -ne $phone.Client) { $attempt.Client.Dispose() }
        }
    }
}

function Send-KitApps($Push, [int]$TimeoutSec = 600) {
    if (!$Push -or !$Push.Files.Count) { return }
    $phone = $null
    $installed = 0
    try {
        $clock = [Diagnostics.Stopwatch]::StartNew()
        $timeoutMs = $TimeoutSec * 1000
        Write-Host "Waiting up to $TimeoutSec seconds for iOS to join Wi-Fi. Leave this window open."
        while (!$phone -and $clock.ElapsedMilliseconds -lt $timeoutMs) {
            # Recheck the route so the PC can join Wi-Fi while the phone starts.
            $route = Get-NetRoute -DestinationPrefix '0.0.0.0/0' -ErrorAction SilentlyContinue |
                Sort-Object { $_.RouteMetric + $_.InterfaceMetric } | Select-Object -First 1
            if ($route) {
                $addr = Get-NetIPAddress -InterfaceIndex $route.InterfaceIndex -AddressFamily IPv4 -ErrorAction SilentlyContinue |
                    Where-Object { $_.IPAddress -notmatch '^(127\.|169\.254\.)' } | Select-Object -First 1
                if ($addr) {
                    $prefix = $addr.IPAddress.Substring(0, $addr.IPAddress.LastIndexOf('.') + 1)
                    $hosts = @(1..254 | ForEach-Object { "$prefix$_" } | Where-Object { $_ -ne $addr.IPAddress })
                    $phone = Find-AppsPhone $hosts $Push.Token $clock $timeoutMs
                }
            }
            $remaining = $timeoutMs - $clock.ElapsedMilliseconds
            if (!$phone -and $remaining -gt 0) { Start-Sleep -Milliseconds ([int][Math]::Min(10000, $remaining)) }
        }
        if (!$phone) {
            Write-Host 'Apps were skipped. Connect the PC and phone to the same Wi-Fi network and try the next boot.' -ForegroundColor Yellow
            return
        }

        Write-Host 'Munch found. Installing apps from the package...'
        $phone.Client.ReceiveTimeout = 300000
        $phone.Client.SendTimeout = 300000
        foreach ($file in $Push.Files) {
            $inputFile = [IO.File]::OpenRead($file.FullName)
            try {
                Write-Host ("  Installing {0} ({1:N1} MiB)..." -f $file.Name, ($inputFile.Length / 1MB))
                Send-AppsLine $phone.Stream "FILE $($inputFile.Length) $($file.Name)"
                $inputFile.CopyTo($phone.Stream)
                do {
                    $line = $phone.Reader.ReadLine()
                    if ($null -eq $line) { throw 'The phone disconnected before reporting the result.' }
                } until ($line -ceq 'DONE 1' -or $line -ceq 'DONE 0')
                if ($line -ceq 'DONE 1') {
                    $installed++
                    Write-Host '    Installed.' -ForegroundColor Green
                } else {
                    Write-Host '    Installation failed on the phone.' -ForegroundColor Yellow
                }
            } finally {
                $inputFile.Dispose()
            }
        }
        Send-AppsLine $phone.Stream 'END'
    } catch {
        Write-Host 'App transfer stopped. Check the Wi-Fi connection and that the IPAs are readable.' -ForegroundColor Yellow
    } finally {
        if ($phone) {
            try { $phone.Reader.Dispose() } finally { $phone.Client.Dispose() }
        }
    }
    Write-Host "Installed $installed of $($Push.Files.Count) IPA files."
}
