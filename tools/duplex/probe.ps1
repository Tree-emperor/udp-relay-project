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
    Write-Host '同机直接回车。仅分机时填写 OMNeT++ 的 IPv4'
    $peer = [Console]::ReadLine()
    if (!$peer) { $peer = $loop }
    $addr = [Net.IPAddress]::Parse($peer)
    if ($addr.AddressFamily -ne 'InterNetwork' -or $addr.ToString() -ne $peer) { throw 'IPv4 格式错误' }
    $bind = if ($peer -eq $loop) { $loop } else { '0.0.0.0' }
    $dir = New-Item -ItemType Directory -Force -Path ("runs\"+(Get-Date -Format yyyyMMdd-HHmmss-fff))
    $u = [Net.Sockets.UdpClient]::new([Net.IPEndPoint]::new([Net.IPAddress]::Loopback,0))
    $probePort = $u.Client.LocalEndPoint.Port
    Assert-FreePorts
    $route = "--dummy-peer=${loop}:$probePort --real-peer=${loop}:$probePort"
    $m = Start-Process .\udp_test.exe -WindowStyle Hidden -PassThru -ArgumentList "--real-local=${loop}:50001 $route --virtual-local=${bind}:50002 --virtual-peer=${peer}:51002" -RedirectStandardOutput "$dir\middle.log" -RedirectStandardError "$dir\error.log"
    Start-Sleep -Milliseconds 500
    Write-Host "日志 $dir"
    if ($m.HasExited) { throw '启动失败，请关闭重复的测试窗口，检查 UDP 50000、50001、50002 和 error.log。' }
    function Show($msg) {
        $line = "$(Get-Date -Format HH:mm:ss.fff) $msg"
        [IO.File]::AppendAllText("$dir\probe.log",$line+[Environment]::NewLine)
        Write-Host $line
    }
    function U16($b,$i) { return ([int]$b[$i]*256 + $b[$i+1]) }
    function Put16($b,$i,$number) {
        $b[$i] = $number -shr 8
        $b[$i+1] = $number -band 255
    }
    # CRC-16/CCITT-FALSE：多项式 0x1021、初值 0xFFFF、不反射、异或 0x0000。
    # 覆盖 75 B 内容区的 B0~B72，结果写入 B73~B74（高字节在前）。
    function Get-Crc16($content) {
        $crc = 0xFFFF
        for ($i=0; $i -lt 73; $i++) {
            $crc = $crc -bxor ([int]$content[$i] -shl 8)
            for ($bit=0; $bit -lt 8; $bit++) {
                if ($crc -band 0x8000) { $crc = (($crc -shl 1) -bxor 0x1021) -band 0xFFFF }
                else { $crc = ($crc -shl 1) -band 0xFFFF }
            }
        }
        return $crc
    }
    function Set-Crc16($b) { Put16 $b 75 (Get-Crc16 ($b[2..76])) }
    function HexBytes($hex) {
        $hex = $hex -replace '[ -]', ''
        return ,([byte[]](0..($hex.Length/2-1) | ForEach-Object { [Convert]::ToByte($hex.Substring(2*$_,2),16) }))
    }
    function Send-Dummy($tx,$seq) {
        $req = [int]$tx[0] -shr 3
        if ($req -notin 1,2,3 -or $tx[2] -ne 2) { throw '须为来源 00、类型 001/010/011、执行侧 02' }
        $id = U16 $tx 3
        if ($sent.ContainsKey("$req/$id")) { Write-Warning "重复编号 $id，按原号发送，对端可能去重。" }
        Put16 $tx 0 (($req -shl 11) -bor $seq)
        Set-Crc16 $tx
        [void]$u.Send($tx,77,$loop,50000)
        $sent["$req/$id"] = $true
        Show "TX 假负载 类型=$req 编号=$id CRC已重算 HEX $([BitConverter]::ToString($tx))"
        return (($seq+1) -band 2047)
    }
    function Menu {
        Write-Host '输入后按回车：1 自填假负载 | 2 实物普通业务 | 3 内置三条连发（会改场景） | Q 退出'
    }
    function Receive-Frame($b,$port) {
        $hex = [BitConverter]::ToString($b)
        [IO.File]::AppendAllText("$dir\probe.log","RX HEX $hex"+[Environment]::NewLine)
        if ($b.Length -ne 77) { Show "包长异常 $($b.Length)"; return }
        $expectedCrc = Get-Crc16 ($b[2..76])
        $actualCrc = U16 $b 75
        if ($expectedCrc -ne $actualCrc) {
            Show "RX CRC错误 expected=$('{0:X4}' -f $expectedCrc) actual=$('{0:X4}' -f $actualCrc)，丢弃"
            return
        }
        $h = U16 $b 0
        $kind = ($h -shr 11) -band 7
        $seq = $h -band 2047
        if (($h -shr 14) -ne 2) { Show "非虚拟来源 header=$h"; return }
        $prefix = "RX 虚拟侧 出口序号=$seq"
        if ($kind -in 4,5 -and $port -eq 50000 -and $b[2] -eq 2) {
            if ($kind -eq 4) {
                $id = U16 $b 3
                $req = [int]$b[5]
                $status = [int]$b[6]
                $count = U16 $b 7
                $name = @{1='分簇';2='SNR/时延';3='业务注入'}[$req]
                $state = @{0='成功';1='参数错误';2='未就绪';3='配置不完整'}[$status]
                $match = if ($sent.ContainsKey("$req/$id")) { '匹配已发指令' } else { '未匹配' }
                $extra = ''
                if ($req -eq 3 -and !$status) { $extra = "源=$($b[9]) 业务序号=$(U16 $b 10)" }
                Show "$prefix ACK $match 类型=$req $name 编号=$id 状态=$status $state 记录=$count $extra"
            } else {
                $n = [int]$b[8]
                Show "$prefix RESULT 源=$($b[3]) 接收=$($b[4]) 目的=$($b[5]) 业务序号=$(U16 $b 6) 长度=$n"
                if ($n -gt 58) { Show '长度越界'; return }
                Show "净业务 HEX $([BitConverter]::ToString($b,9,$n))"
            }
        } elseif ($port -eq 50001 -and $kind -le 2) {
            $label = @('普通业务','建网控制','运维')[$kind]
            $file = "rx-$([guid]::NewGuid().ToString('N')).bin"
            [IO.File]::WriteAllBytes("$dir\$file",[byte[]]$b[2..76])
            Show "$prefix 类型=$kind $label 项目报文=75字节 CRC=OK 文件=$file"
            Show "项目 HEX $([BitConverter]::ToString($b,2))"
        } else { Show "$prefix 通道或字段异常 类型=$kind 端口=$port" }
    }
    $samples = @(
'08 00 02 00 15 12 07 10 08 10 09 10 0A 10 0B 10 0C 10 0D 20 0E 20 0F 20 10 20 11 20 12 20 13 30 14 30 15 30 16 30 17 30 18 30 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 43 60'
'10 01 02 00 01 00 00 12 07 B4 B0 08 B4 B0 09 B4 B0 0A B4 B3 0B B4 B0 0C B4 B0 0D B4 B0 0E B4 B0 0F B4 B0 10 B4 B0 11 B4 B0 12 B4 B0 13 B4 B0 14 B4 B0 15 B4 B0 16 B4 B0 17 B4 B0 18 B4 B0 00 00 00 00 00 00 00 00 00 00 00 00 00 F0 6D'
'18 02 02 00 19 09 0A 3A 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 41 A1 A2 A3 A4 A5 A6 A7 A8 A9 AA AB AC AD AE AF B0 42 00 00 00 00 00 00 00 00 00 00 B8 FB'
    )
    # Console.ReadLine on a worker thread keeps UDP processing active during user input.
    Add-Type 'public static class MenuInput { public static System.Threading.Tasks.Task<string> Next() { return System.Threading.Tasks.Task.Factory.StartNew<string>(() => System.Console.ReadLine()); } }'
    $sent = @{}
    $round = $dummySeq = $realSeq = 0
    $needBody = $false
    Show "持续监听。确认对方已监听 ${peer}:51002 再发送。ACK/RESULT 只展示，不等待。"
    Menu
    $read = [MenuInput]::Next()
    while ($true) {
        if ($m.HasExited) { throw '中间层退出，请查 error.log。10054 时检查对方监听端口。' }
        if ($u.Client.Poll(30000,'SelectRead')) {
            $from = [Net.IPEndPoint]::new([Net.IPAddress]::Any,0)
            $b = $u.Receive([ref]$from)
            Receive-Frame $b $from.Port
        }
        if (!$read.IsCompleted) { continue }
        $text = $read.GetAwaiter().GetResult()
        if ($null -eq $text -or $text.Trim() -eq 'q') { break }
        $value = $text.Trim().Trim('"')
        if ($value -eq '3' -and !$needBody) {
            # Skip IDs used by manually submitted commands.
            while ($round -le 65510 -and ($sent.ContainsKey("1/$(21+$round)") -or
                $sent.ContainsKey("2/$(1+$round)") -or $sent.ContainsKey("3/$(25+$round)"))) { $round++ }
            if ($round -gt 65510) { Show '指令号用尽，请双方重置会话。'; break }
            foreach ($sample in $samples) {
                $tx = HexBytes $sample
                Put16 $tx 3 ((U16 $tx 3) + $round)
                $dummySeq = Send-Dummy $tx $dummySeq
            }
            $round++
            Menu
        } elseif ($value -in '1','2') {
            $needBody = $true
            $size = if ($value -eq '1') { 77 } else { 75 }
            $hint = if ($size -eq 77) { '完整假负载指令，含网口头，会修改场景或注入业务' } else { '普通业务，不含网口头' }
            Write-Host "$hint。输入 $size 字节 HEX 或二进制文件完整路径，回车发送。空行取消。"
        } elseif ($needBody -and $value) {
            try {
                if ([IO.File]::Exists($value)) {
                    if ((Get-Item -LiteralPath $value).Length -ne $size) { throw "文件必须为 $size 字节" }
                    $body = [IO.File]::ReadAllBytes($value)
                } else {
                    $hex = $value -replace '[\s-]', ''
                    if ($hex.Length -ne 2*$size -or $hex -notmatch '^[0-9a-f]+$') { throw "请输入 $size 字节 HEX 或检查路径" }
                    $body = HexBytes $hex
                }
                if ($body.Length -ne $size) { throw '长度错误' }
                if ($size -eq 77) {
                    $dummySeq = Send-Dummy $body $dummySeq
                } else {
                    $tx = [byte[]]::new(77)
                    Put16 $tx 0 (0x4000 -bor $realSeq)
                    [Array]::Copy($body,0,$tx,2,75)
                    [void]$u.Send($tx,77,$loop,50001)
                    $realSeq = ($realSeq+1) -band 2047
                    Show "TX 实物普通业务 HEX $([BitConverter]::ToString($tx))"
                }
                $needBody = $false
                Menu
            } catch { Write-Warning "$_ 请重输或回车取消。" }
        } else { $needBody = $false; Menu }
        $read = [MenuInput]::Next()
    }
    exit 0

} catch { Write-Host $_ -ForegroundColor Red; if ($dir) { "$_" | Out-File "$dir\probe.log" -Append }; exit 1 }
finally {
    if ($m -and !$m.HasExited) { $m.Kill(); $m.WaitForExit() }
    if ($u) { $u.Close() }
}
