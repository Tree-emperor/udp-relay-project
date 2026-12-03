@echo off
cd /d "%~dp0"
set LOGDIR=%~dp0logs
if not exist "%LOGDIR%" mkdir "%LOGDIR%"
echo Dummy logs: %LOGDIR%\dummy-*.log
udp_sender.exe --kind=config --batch=1 --count=1 --seq-base=0 --timeout-ms=2500 > "%LOGDIR%\dummy-config.log" 2>&1
udp_sender.exe --kind=cluster --batch=2 --nodes=18 --clusters=3 --count=1 --seq-base=1 --timeout-ms=2500 > "%LOGDIR%\dummy-cluster.log" 2>&1
udp_sender.exe --kind=config --mode=per-link --all-links=1 --batch=3 --interval-ms=20 --seq-base=2 --timeout-ms=4000 > "%LOGDIR%\dummy-link.log" 2>&1
udp_sender.exe --kind=inject --batch=25 --src=22 --dst=8 --count=1 --seq-base=20 --timeout-ms=2500 > "%LOGDIR%\dummy-inject.log" 2>&1
echo Done. Check logs\ (open each dummy-*.log to read results).
pause
