param([Parameter(Mandatory=$true)][string]$MiddleExe)
$ErrorActionPreference = 'Stop'
$exe = (Resolve-Path -LiteralPath $MiddleExe).Path
$d = "$PSScriptRoot\..\..\crosslink\OMNeT"
& "$env:WINDIR\Microsoft.NET\Framework\v4.0.30319\csc.exe" /nologo "/out:$d\Start.exe" "/resource:$exe,udp_test.exe" "/resource:$PSScriptRoot\probe.ps1,probe.ps1" "$PSScriptRoot\Launcher.cs"
if ($LASTEXITCODE) { throw 'Build failed' }
Compress-Archive "$d\Start.exe","$d\Guide.pdf","$d\Samples.txt" "$d\..\OMNeT-Duplex.zip" -Force
