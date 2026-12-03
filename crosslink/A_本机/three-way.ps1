$ErrorActionPreference = 'Stop'
Set-Location -LiteralPath $PSScriptRoot

function Read-Peer($side, $defaultPort) {
    while ($true) {
        $ip = (Read-Host "$side IPv4").Trim()
        $addr = $null
        if ([Net.IPAddress]::TryParse($ip, [ref]$addr) -and
            $addr.AddressFamily -eq 'InterNetwork' -and $addr.ToString() -eq $ip -and
            $addr.GetAddressBytes()[0] -in (1..223)) { break }
        Write-Host '请输入点分十进制单播 IPv4 地址。'
    }
    while ($true) {
        $port = (Read-Host "$side 监听端口 [回车用 $defaultPort]").Trim()
        if (!$port) { $port = "$defaultPort" }
        if ($port -match '^[0-9]{1,5}$' -and [int]$port -ge 1 -and [int]$port -le 65535) {
            return "${ip}:$([int]$port)"
        }
        Write-Host '端口范围为 1 至 65535。'
    }
}

try {
    if (!(Test-Path .\udp_test.exe -PathType Leaf)) { throw '请将 udp_test.exe 放在脚本旁。' }
    $v = Read-Peer '虚拟侧 OMNeT++' 51002
    $r = Read-Peer '实物侧节点或网关' 51001
    if ($v -eq $r) { throw '两侧地址和端口不能完全相同。' }
    $folder = Join-Path $PSScriptRoot 'runs'
    [IO.Directory]::CreateDirectory($folder) | Out-Null
    $path = Join-Path $folder ("middle-{0}-{1}.log" -f (Get-Date -Format yyyyMMdd-HHmmss), $PID)
    $log = [IO.StreamWriter]::new($path, $false, [Text.Encoding]::UTF8)
    $log.AutoFlush = $true
    Write-Host "日志 $path"
    Write-Host '按 Ctrl+C 停止。若提示终止批处理，输入 Y。'
    # Merge native stderr before PowerShell so diagnostic lines never stop logging.
    $cmd = ".\udp_test.exe --virtual-local=0.0.0.0:50002 --virtual-peer=$v --real-local=0.0.0.0:50001 --real-peer=$r 2>&1"
    $log.WriteLine($cmd)
    & $env:ComSpec /d /c $cmd | ForEach-Object {
        $line = "$(Get-Date -Format HH:mm:ss.fff) $_"
        $log.WriteLine($line)
        Write-Host $line
    }
    exit $LASTEXITCODE
} catch {
    Write-Host $_ -ForegroundColor Red
    exit 1
} finally {
    if ($log) { $log.Dispose() }
}
