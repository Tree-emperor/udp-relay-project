$ErrorActionPreference = 'Stop'
Set-Location -LiteralPath $PSScriptRoot
function Clear-OrphanRelay {
    $root = Split-Path -Parent $PSScriptRoot
    $pattern = '^' + [regex]::Escape($root) + '\\[0-9a-f]{32}\\udp_test\.exe$'
    foreach ($proc in [Diagnostics.Process]::GetProcessesByName('udp_test')) {
        try {
            if ($proc.SessionId -ne [Diagnostics.Process]::GetCurrentProcess().SessionId) { continue }
            # Pin the process object through inspection and termination to avoid PID reuse.
            $null = $proc.Handle
            $path = $proc.MainModule.FileName
            if ($path -notmatch $pattern -or (Split-Path -Parent $path) -eq $PSScriptRoot) { continue }
            $info = Get-CimInstance Win32_Process -Filter "ProcessId=$($proc.Id)"
            if (!$info.ParentProcessId -or $info.ExecutablePath -ne $path -or
                $info.CommandLine -notmatch '--real-local=127\.0\.0\.1:50001\s' -or
                $info.CommandLine -notmatch '--virtual-local=(127\.0\.0\.1|0\.0\.0\.0):50002\s') { continue }
            $owner = Invoke-CimMethod -InputObject $info -MethodName GetOwnerSid
            if ($owner.ReturnValue -ne 0 -or $owner.Sid -ne [Security.Principal.WindowsIdentity]::GetCurrent().User.Value) { continue }
            $sha = [Security.Cryptography.SHA256]::Create()
            try {
                $old = $sha.ComputeHash([IO.File]::ReadAllBytes($path))
                $current = $sha.ComputeHash([IO.File]::ReadAllBytes("$PSScriptRoot\udp_test.exe"))
                if ([BitConverter]::ToString($old) -ne [BitConverter]::ToString($current)) { continue }
            } finally { $sha.Dispose() }
            if (Get-CimInstance Win32_Process -Filter "ProcessId=$($info.ParentProcessId)") {
                Write-Host "保留 PID $($proc.Id)，父进程仍在。"
                continue
            }
            if (!$proc.HasExited) {
                $proc.Kill()
                if (!$proc.WaitForExit(3000)) { throw '等待退出超时' }
                Write-Host "已清理旧中间层 PID $($proc.Id)，日志保留。"
            }
        } catch {
            Write-Warning "无法确认或清理 PID $($proc.Id)：$_"
        } finally { $proc.Dispose() }
    }
}

function Assert-FreePorts {
    foreach ($ep in [Net.NetworkInformation.IPGlobalProperties]::GetIPGlobalProperties().GetActiveUdpListeners()) {
        if ($ep.Port -in 50000,50001,50002) {
            $owners = @(Get-NetUDPEndpoint -LocalPort $ep.Port -ErrorAction SilentlyContinue | Select-Object -ExpandProperty OwningProcess -Unique)
            throw "UDP $($ep.Port) 已占用 (PID $($owners -join ', '))。请检查是否有其他测试窗口。"
        }
    }
}
try {
    Clear-OrphanRelay
    Assert-FreePorts
    $loop = '127.0.0.1'
    $peer = Read-Host '同机直接回车。仅分机时填写 OMNeT++ 的 IPv4'
    if (!$peer) { $peer = $loop }
    $addr = [Net.IPAddress]::Parse($peer)
    if ($addr.AddressFamily -ne 'InterNetwork' -or $addr.ToString() -ne $peer) { throw 'IPv4 格式错误' }
    $bind = if ($peer -eq $loop) { $loop } else { '0.0.0.0' }
    $value = (Read-Host '回车发送三条内置假负载指令。仅普通业务模式输入 75 字节 HEX 或文件路径').Trim().Trim('"')
    if (!$value) { $body = $null } elseif ([IO.File]::Exists($value)) {
        if ((Get-Item -LiteralPath $value).Length -ne 75) { throw '文件必须恰好 75 字节。' }
        $body = [IO.File]::ReadAllBytes($value)
    } else {
        $hex = $value -replace '[ -]', ''
        if ($hex -notmatch '^[0-9a-f]{150}$') { throw '请输入 150 个十六进制字符，可用空格或连字符分隔，或检查文件路径。' }
        $body = [byte[]](0..74 | ForEach-Object { [Convert]::ToByte($hex.Substring(2*$_,2),16) })
    }
    if ($value -and $body.Length -ne 75) { throw '项目报文长度错误。' }
    $dir = New-Item -ItemType Directory -Force -Path ("runs\"+(Get-Date -Format yyyyMMdd-HHmmss-fff))
    $u = [Net.Sockets.UdpClient]::new([Net.IPEndPoint]::new([Net.IPAddress]::Loopback,0))
    $probePort = $u.Client.LocalEndPoint.Port
    Assert-FreePorts
    $route = if ($value) { "--real-peer=${loop}:$probePort" } else { "--dummy-peer=${loop}:$probePort --real-peer=${loop}:$probePort" }
    $m = Start-Process .\udp_test.exe -WindowStyle Hidden -PassThru -ArgumentList "--real-local=${loop}:50001 $route --virtual-local=${bind}:50002 --virtual-peer=${peer}:51002" -RedirectStandardOutput "$dir\middle.log" -RedirectStandardError "$dir\error.log"
    Start-Sleep -Milliseconds 500
    Write-Host "日志 $dir"
    if ($m.HasExited) { throw '启动失败，请关闭重复的测试窗口，检查 UDP 50000、50001、50002 和 error.log。' }
    [void](Read-Host "确认 OMNeT++ 监听 ${peer}:51002 后按回车开始发送")
    if (!$value) {
        function Trace-Load($msg) {
            $msg | Tee-Object "$dir\probe.log" -Append | Out-Host
        }
        function U16($b,$i) { return ([int]$b[$i]*256 + $b[$i+1]) }
        $samples = @(
            '08 00 02 00 15 12 07 10 08 10 09 10 0A 10 0B 10 0C 10 0D 20 0E 20 0F 20 10 20 11 20 12 20 13 30 14 30 15 30 16 30 17 30 18 30 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00'
            '10 01 02 00 01 00 00 12 07 B4 B0 08 B4 B0 09 B4 B0 0A B4 B0 0B B4 B0 0C B4 B0 0D B4 B0 0E B4 B0 0F B4 B0 10 B4 B0 11 B4 B0 12 B4 B0 13 B4 B0 14 B4 B0 15 B4 B0 16 B4 B0 17 B4 B0 18 B4 B0 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00'
            '18 02 02 00 19 09 0A 3C 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 42 00 00 00 00 00 00 00 00 00 00'
        )
        Trace-Load '假负载模式。按原样发送分簇、链路参数、9 → 10 业务。分簇表全为成员。'
        foreach ($line in $samples) {
            $tx = [byte[]]($line.Split(' ') | ForEach-Object { [Convert]::ToByte($_,16) })
            $req = $tx[0] -shr 3
            $id = U16 $tx 3
            $ack = $false
            $results = @{}
            [void]$u.Send($tx,77,$loop,50000)
            Trace-Load "TX request=$req id=$id $line"
            $clock = [Diagnostics.Stopwatch]::StartNew()
            while ($true) {
                if ($m.HasExited) { throw '中间层已退出，请查 error.log。' }
                if ($clock.Elapsed.TotalSeconds -gt 180) {
                    if ($ack) { throw '业务已受理，未收到匹配的 RESULT，交付未验证。' }
                    throw "未收到匹配 ACK id=$id，停止后续指令。"
                }
                if (!$u.Client.Poll(200000,'SelectRead')) { continue }
                $from = [Net.IPEndPoint]::new([Net.IPAddress]::Any,0)
                $b = $u.Receive([ref]$from)
                Trace-Load "RX $([BitConverter]::ToString($b))"
                if ($from.Port -ne 50000 -or $b.Length -ne 77 -or $b[2] -ne 2) { continue }
                $kind = $b[0] -band 248
                if ($kind -eq 160 -and (U16 $b 3) -eq $id -and $b[5] -eq $req -and !$ack) {
                    $records = U16 $b 7
                    Trace-Load "INTERFACE OK 双向已通。ACK id=$id status=$($b[6]) records=$records"
                    if ($b[6] -ne 0) { throw "对方未成功执行指令 $id，停止后续指令。" }
                    if ($req -ne 3) {
                        if ($records -ne 18) { throw '配置生效记录数应为 18。' }
                        break
                    }
                    if ($records -ne 0 -or $b[9] -ne 9) { throw '注入 ACK 的记录数或源 ID 不符。' }
                    $flow = U16 $b 10
                    $ack = $true
                    Trace-Load "ACK 3/3 PASS。业务序号 $flow，等待交付结果。"
                } elseif ($kind -eq 168 -and $req -eq 3 -and $b[3] -eq 9) {
                    $results[(U16 $b 6)] = $b
                }
                if ($ack -and $results.ContainsKey($flow)) {
                    $r = $results[$flow]
                    if ($r[4] -ne 10 -or $r[5] -ne 10 -or $r[8] -ne 60) { throw 'RESULT 接收节点、目的或长度不符。' }
                    for ($i=0; $i -lt 60; $i++) {
                        if ($r[9+$i] -ne $tx[8+$i]) { throw "业务内容不一致，偏移 $i。" }
                    }
                    Trace-Load "DELIVERY PASS 9 -> 10 flow=$flow length=60 bytes=PASS"
                    exit 0
                }
            }
        }
    }

    $tx = [byte[]]::new(77)
    $tx[0] = 0x40
    [Array]::Copy($body,0,$tx,2,75)
    [void]$u.Send($tx,77,$loop,50001)
    "TX 01/000 $([BitConverter]::ToString($tx)) 等待虚拟侧普通业务 180 秒。" | Tee-Object "$dir\probe.log"
    $end = (Get-Date).AddSeconds(180)
    while ((Get-Date) -lt $end) {
        if ($m.HasExited) { throw '中间层已退出，请查 error.log，确认对方正在监听。' }
        if (!$u.Client.Poll(200000,'SelectRead')) { continue }
        $from = [Net.IPEndPoint]::new([Net.IPAddress]::Any,0)
        $b = $u.Receive([ref]$from)
        [BitConverter]::ToString($b) | Tee-Object "$dir\probe.log" -Append
        if ($from.Port -eq 50001 -and $b.Length -eq 77 -and ($b[0] -band 248) -eq 128) {
            [IO.File]::WriteAllBytes((Join-Path $dir 'rx75.bin'),[byte[]]$b[2..76])
            'RX 10/000 收到普通业务帧。仅检查长度和网口头，请双方核对内容与 CRC。'  | Tee-Object "$dir\probe.log" -Append
            Start-Sleep -Milliseconds 200
            exit 0
        }
        Write-Host '收到其他包，请核对网口头。'
    }
    throw '超时未收到虚拟侧普通业务。检查两端日志后重试。'
} catch { Write-Host $_ -ForegroundColor Red; if ($dir) { "$_" | Out-File "$dir\probe.log" -Append }; exit 1 }
finally {
    if ($m -and !$m.HasExited) { $m.Kill(); $m.WaitForExit() }
    if ($u) { $u.Close() }
}
