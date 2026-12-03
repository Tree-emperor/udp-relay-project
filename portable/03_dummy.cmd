@echo off
cd /d "%~dp0"
echo Dummy: send a 77-byte config command to the middle layer.
echo Local 127.0.0.1:51000, destination 127.0.0.1:50000.
udp_sender.exe --kind=config --batch=1 --count=1 --timeout-ms=2500
echo.
echo To inject payload instead, run:
echo   udp_sender.exe --kind=inject --batch=25 --src=22 --dst=8 --count=1
pause
