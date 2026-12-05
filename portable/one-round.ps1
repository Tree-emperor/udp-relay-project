$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$run = Join-Path $root ('runs\' + (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))
New-Item -ItemType Directory -Path $run -Force | Out-Null
foreach ($name in @('udp_sender.exe','udp_test.exe','udp_receiver.exe')) {
    Copy-Item -LiteralPath (Join-Path $root $name) -Destination $run
}
if (Get-Process udp_sender,udp_test,udp_receiver -ErrorAction SilentlyContinue) {
    throw 'Existing demo process found. Stop it before running this test.'
}
function Start-Local([string]$name, [string]$arguments, [string]$log, [string]$err) {
    $info = New-Object System.Diagnostics.ProcessStartInfo
    $info.FileName = "$env:SystemRoot\System32\cmd.exe"
    $info.Arguments = '/d /c ""' + (Join-Path $run $name) + '" ' + $arguments + ' > "' + $log + '" 2> "' + $err + '""'
    $info.WorkingDirectory = $run
    $info.UseShellExecute = $false
    $info.CreateNoWindow = $true
    return [System.Diagnostics.Process]::Start($info)
}
function Run-Dummy([string]$label, [string]$arguments) {
    $proc = Start-Local 'udp_sender.exe' $arguments `
        (Join-Path $run ("dummy-$label.log")) (Join-Path $run ("dummy-$label.err"))
    if (-not $proc.WaitForExit(30000)) { throw "Dummy $label command timeout." }
    $proc.Dispose()
    return Get-Content (Join-Path $run ("dummy-$label.log")) -Raw
}
$middle = $null
$node = $null
try {
    $middle = Start-Local 'udp_test.exe' '--real-local=127.0.0.1:50001' `
        (Join-Path $run 'middle.log') (Join-Path $run 'middle.err')
    Start-Sleep -Milliseconds 800
    $node = Start-Local 'udp_receiver.exe' `
        '--side=virtual --local=127.0.0.1:51002 --peer=127.0.0.1:50002 --quiet-ms=5000' `
        (Join-Path $run 'node.log') (Join-Path $run 'node.err')
    Start-Sleep -Milliseconds 800
    if ($middle.HasExited -or $node.HasExited) { throw 'Middle or node exited before test.' }

    $configText = Run-Dummy 'config' '--kind=config --batch=1 --count=1 --timeout-ms=2000'
    $configOk = $configText -match 'ACK source=virtual.*request=2\(snr-delay-config\).*status=0\(success\).*records=18' -and
                $configText -match 'Responses: 1/1'

    $clusterText = Run-Dummy 'cluster' '--kind=cluster --batch=2 --nodes=18 --clusters=3 --count=1 --seq-base=1 --timeout-ms=2000'
    $clusterOk = $clusterText -match 'ACK source=virtual.*request=1\(cluster-config\).*status=0\(success\).*records=18' -and
                 $clusterText -match 'Responses: 1/1'

    $linkText = Run-Dummy 'link' '--kind=config --mode=per-link --all-links=1 --batch=3 --interval-ms=20 --seq-base=2 --timeout-ms=4000'
    $linkOk = $linkText -match 'status=0\(success\).*records=306' -and
              $linkText -match 'Responses: 18/18'

    $injectText = Run-Dummy 'inject' '--kind=inject --batch=25 --src=22 --dst=8 --count=1 --seq-base=20 --timeout-ms=2500'
    $injectOk = $injectText -match 'ACK source=virtual.*request=3\(payload-inject\).*status=0\(success\)' -and
                $injectText -match 'RESULT source=virtual.*length=58' -and
                $injectText -match 'MATCH cmd=25 .*bytes=PASS' -and
                $injectText -match 'Responses: 2/2'

    # 5.3：结果先于回执到达时假负载应缓存并按映射补做比对。
    & "$env:SystemRoot\System32\taskkill.exe" /PID $node.Id /T /F | Out-Null
    $node.Dispose()
    $node = Start-Local 'udp_receiver.exe' `
        '--side=virtual --local=127.0.0.1:51002 --peer=127.0.0.1:50002 --result-first=1 --seq-base=22 --quiet-ms=5000' `
        (Join-Path $run 'node-reverse.log') (Join-Path $run 'node-reverse.err')
    Start-Sleep -Milliseconds 800
    $reverseText = Run-Dummy 'reverse' `
        '--kind=inject --batch=26 --src=22 --dst=8 --count=1 --seq-base=21 --timeout-ms=2500'
    $reverseOk = $reverseText -match 'RESULT buffered \(ACK pending\)' -and
                 $reverseText -match 'MATCH cmd=26 .*bytes=PASS' -and
                 $reverseText -match 'Responses: 2/2'

    # 5.3：没有最终节点回报时应明确报告未完成。
    & "$env:SystemRoot\System32\taskkill.exe" /PID $node.Id /T /F | Out-Null
    $node.Dispose()
    $node = $null
    $missingText = Run-Dummy 'missing' `
        '--kind=inject --batch=27 --src=22 --dst=8 --count=1 --seq-base=22 --timeout-ms=1200'
    $missingOk = $missingText -match 'INCOMPLETE cmd=27:' -and
                 $missingText -match 'Responses: 0/2'

    $middleText = Get-Content (Join-Path $run 'middle.log') -Raw
    $matches = @([regex]::Matches($middleText, 'local elapsed=([0-9.]+) ms'))
    $elapsed = @($matches | ForEach-Object {
        [double]::Parse($_.Groups[1].Value, [Globalization.CultureInfo]::InvariantCulture) * 1000
    } | Sort-Object)
    $stats = if ($elapsed.Count -gt 0) { $elapsed | Measure-Object -Minimum -Maximum -Average } else { $null }
    $text = @(
        'Middle-layer protocol round (V2.1 58B, CRC-16/CCITT-FALSE)',
        ('Config ACK: {0}; Cluster ACK: {1}; Link ACK: {2}; Inject MATCH: {3}' -f $configOk, $clusterOk, $linkOk, $injectOk),
        ('Result-before-ACK: {0}; Missing-result reported: {1}' -f $reverseOk, $missingOk),
        ('Forwarded datagrams: {0}' -f $matches.Count),
        $(if ($stats) { ('Forward elapsed us: Min={0:F3} Mean={1:F3} Max={2:F3}' -f $stats.Minimum,$stats.Average,$stats.Maximum) } else { 'Forward elapsed us: n/a' }),
        ('Saved in: ' + $run)
    )
    $text | Set-Content -Encoding UTF8 (Join-Path $run 'summary.txt')
    $text | ForEach-Object { Write-Host $_ }
    if (-not $configOk -or -not $clusterOk -or -not $linkOk -or -not $injectOk -or
        -not $reverseOk -or -not $missingOk) {
        throw 'Protocol round failed. Inspect logs.'
    }
} finally {
    foreach ($proc in @($node,$middle)) {
        if ($null -ne $proc -and -not $proc.HasExited) {
            & "$env:SystemRoot\System32\taskkill.exe" /PID $proc.Id /T /F | Out-Null
        }
        if ($null -ne $proc) { $proc.Dispose() }
    }
}
[Environment]::Exit(0)
