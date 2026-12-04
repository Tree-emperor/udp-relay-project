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
    $value = (Read-Host '粘贴完整 75 字节项目报文 HEX，或输入二进制文件的完整路径（不含网口头）').Trim().Trim('"')
    if ([IO.File]::Exists($value)) {
        if ((Get-Item -LiteralPath $value).Length -ne 75) { throw '文件必须恰好 75 字节。' }
        $body = [IO.File]::ReadAllBytes($value)
    } else {
        $hex = $value -replace '[ -]', ''
        if ($hex -notmatch '^[0-9a-f]{150}$') { throw '请输入 150 个十六进制字符，可用空格或连字符分隔，或检查文件路径。' }
        $body = [byte[]](0..74 | ForEach-Object { [Convert]::ToByte($hex.Substring(2*$_,2),16) })
    }
    if ($body.Length -ne 75) { throw '项目报文长度错误。' }
    $dir = New-Item -ItemType Directory -Force -Path ("runs\"+(Get-Date -Format yyyyMMdd-HHmmss-fff))
    $u = [Net.Sockets.UdpClient]::new([Net.IPEndPoint]::new([Net.IPAddress]::Loopback,0))
    $probePort = $u.Client.LocalEndPoint.Port
    Assert-FreePorts
    $m = Start-Process .\udp_test.exe -WindowStyle Hidden -PassThru -ArgumentList "--real-local=${loop}:50001 --real-peer=${loop}:$probePort --virtual-local=${bind}:50002 --virtual-peer=${peer}:51002" -RedirectStandardOutput "$dir\middle.log" -RedirectStandardError "$dir\error.log"
    Start-Sleep -Milliseconds 500
    Write-Host "日志 $dir"
    if ($m.HasExited) { throw '启动失败，请关闭重复的测试窗口，检查 UDP 50000、50001、50002 和 error.log。' }
    [void](Read-Host "确认 OMNeT++ 监听 ${peer}:51002 后按回车发一包")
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
} catch { Write-Host $_ -ForegroundColor Red; exit 1 }
finally {
    if ($m -and !$m.HasExited) { $m.Kill(); $m.WaitForExit() }
    if ($u) { $u.Close() }
}
