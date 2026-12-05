$ErrorActionPreference = 'Stop'
$root = 'C:\udp-win7-test'
$share = '\\VBOXSVR\udpbuild'
$run = Join-Path $root ('runs\' + (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))
New-Item -ItemType Directory -Path $run -Force | Out-Null

Get-Process udp_sender,udp_test,udp_receiver -ErrorAction SilentlyContinue | Stop-Process -Force

function Start-One($name, $arguments, $logName, $errName) {
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = Join-Path $root $name
    $psi.Arguments = $arguments
    $psi.WorkingDirectory = $run
    $psi.UseShellExecute = $false
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $p = [System.Diagnostics.Process]::Start($psi)
    return @{ Process = $p; Out = (Join-Path $run $logName); Err = (Join-Path $run $errName) }
}

function Finish-One($item, $timeoutMs) {
    $item.Process.WaitForExit($timeoutMs) | Out-Null
    if (-not $item.Process.HasExited) { Stop-Process -Id $item.Process.Id -Force }
    [System.IO.File]::WriteAllText($item.Out, $item.Process.StandardOutput.ReadToEnd())
    [System.IO.File]::WriteAllText($item.Err, $item.Process.StandardError.ReadToEnd())
}

$middle = Start-One 'udp_test.exe' '--real-local=127.0.0.1:50001' 'middle.log' 'middle.err'
Start-Sleep -Milliseconds 1000
$node = Start-One 'udp_receiver.exe' '--side=virtual --local=127.0.0.1:51002 --peer=127.0.0.1:50002 --quiet-ms=10000' 'node.log' 'node.err'
Start-Sleep -Milliseconds 1000

$config = Start-One 'udp_sender.exe' '--kind=config --batch=1 --count=1 --timeout-ms=2000' 'dummy-config.log' 'dummy-config.err'
Finish-One $config 15000
$inject = Start-One 'udp_sender.exe' '--kind=inject --batch=25 --src=22 --dst=8 --count=1 --seq-base=1 --timeout-ms=2000' 'dummy-inject.log' 'dummy-inject.err'
Finish-One $inject 15000

$configText = [System.IO.File]::ReadAllText((Join-Path $run 'dummy-config.log'))
$injectText = [System.IO.File]::ReadAllText((Join-Path $run 'dummy-inject.log'))
$configOk = $configText -match 'ACK source=virtual.*status=0\(success\).*records=18' -and $configText -match 'Responses: 1/1'
$injectOk = $injectText -match 'ACK source=virtual.*request=3.*status=0\(success\)' -and $injectText -match 'RESULT source=virtual.*length=58' -and $injectText -match 'Responses: 2/2'

Stop-Process -Id $node.Process.Id -Force -ErrorAction SilentlyContinue
Stop-Process -Id $middle.Process.Id -Force -ErrorAction SilentlyContinue
Start-Sleep -Milliseconds 200
[System.IO.File]::WriteAllText((Join-Path $run 'middle.log'), $middle.Process.StandardOutput.ReadToEnd())
[System.IO.File]::WriteAllText((Join-Path $run 'middle.err'), $middle.Process.StandardError.ReadToEnd())

$middleText = [System.IO.File]::ReadAllText((Join-Path $run 'middle.log'))
$matches = @([regex]::Matches($middleText, 'local elapsed=([0-9.]+) ms'))
$elapsed = @($matches | ForEach-Object {
    [double]::Parse($_.Groups[1].Value, [Globalization.CultureInfo]::InvariantCulture) * 1000
} | Sort-Object)
$stats = if ($elapsed.Count -gt 0) { $elapsed | Measure-Object -Minimum -Maximum -Average } else { $null }
$text = @(
    'Win7 middle-layer protocol round (2026-11-28 draft)',
    ('Config ACK: {0}; Inject ACK+RESULT: {1}' -f $configOk, $injectOk),
    ('Forwarded datagrams: {0}' -f $matches.Count),
    $(if ($stats) { ('Forward elapsed us: Min={0:F3} Mean={1:F3} Max={2:F3}' -f $stats.Minimum,$stats.Average,$stats.Maximum) } else { 'Forward elapsed us: n/a' })
)
[System.IO.File]::WriteAllText((Join-Path $run 'summary.txt'), ($text -join "`r`n"))
Copy-Item -LiteralPath (Join-Path $run 'summary.txt') -Destination (Join-Path $share 'win7-summary.txt') -Force
Copy-Item -LiteralPath (Join-Path $run 'middle.log') -Destination (Join-Path $share 'win7-middle.log') -Force
