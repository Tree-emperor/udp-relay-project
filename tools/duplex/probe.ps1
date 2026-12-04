$ErrorActionPreference = 'Stop'
Set-Location -LiteralPath $PSScriptRoot
try {
    $loop = '127.0.0.1'
    $peer = Read-Host '同机直接回车。仅分机时填写 OMNeT++ 的 IPv4'
    if (!$peer) { $peer = $loop }
    $addr = [Net.IPAddress]::Parse($peer)
    if ($addr.AddressFamily -ne 'InterNetwork' -or $addr.ToString() -ne $peer) { throw 'IPv4 格式错误' }
    $bind = if ($peer -eq $loop) { $loop } else { '0.0.0.0' }
    $dir = New-Item -ItemType Directory -Force -Path ("runs\"+(Get-Date -Format yyyyMMdd-HHmmss-fff))
    $u = [Net.Sockets.UdpClient]::new([Net.IPEndPoint]::new([Net.IPAddress]::Loopback,0))
    $probePort = $u.Client.LocalEndPoint.Port
    $m = Start-Process .\udp_test.exe -WindowStyle Hidden -PassThru -ArgumentList "--real-local=${loop}:50001 --real-peer=${loop}:$probePort --virtual-local=${bind}:50002 --virtual-peer=${peer}:51002" -RedirectStandardOutput "$dir\middle.log" -RedirectStandardError "$dir\error.log"
    Start-Sleep -Milliseconds 500
    Write-Host "日志 $dir"
    if ($m.HasExited) { throw '启动失败，请关闭重复的测试窗口，检查 UDP 50000、50001、50002 和 error.log。' }
    [void](Read-Host "确认 OMNeT++ 监听 ${peer}:51002 后按回车发一包")
    $tx = [byte[]]::new(77)
    $tx[0] = 0x40
    $tx[2] = 0x41
    [void]$u.Send($tx,77,$loop,50001)
    'TX A 已送入中间层。请对方确认收到 A，再发 B。等待 180 秒。' | Tee-Object "$dir\probe.log"
    $end = (Get-Date).AddSeconds(180)
    while ((Get-Date) -lt $end) {
        if ($m.HasExited) { throw '中间层已退出，请查 error.log，确认对方正在监听。' }
        if (!$u.Client.Poll(200000,'SelectRead')) { continue }
        $from = [Net.IPEndPoint]::new([Net.IPAddress]::Any,0)
        $b = $u.Receive([ref]$from)
        [BitConverter]::ToString($b) | Tee-Object "$dir\probe.log" -Append
        if ($from.Port -eq 50001 -and $b.Length -eq 77 -and ($b[0] -band 248) -eq 128 -and $b[2] -eq 66 -and !($b[3..76] -ne 0)) {
            'RX B PASS。还需对方确认收到 A，才算双向通过。' | Tee-Object "$dir\probe.log" -Append
            Start-Sleep -Milliseconds 200
            exit 0
        }
        Write-Host '收到其他包，请核对 B 的格式。'
    }
    throw '超时未收到有效 B。检查两端日志后重试。'
} catch { Write-Host $_ -ForegroundColor Red; exit 1 }
finally {
    if ($m -and !$m.HasExited) { $m.Kill(); $m.WaitForExit() }
    if ($u) { $u.Close() }
}
