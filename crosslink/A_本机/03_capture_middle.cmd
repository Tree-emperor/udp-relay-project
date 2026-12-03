@echo off
cd /d "%~dp0"
set PEER_IP=
set /p PEER_IP=Enter virtual-node PC IP (peer): 
if "%PEER_IP%"=="" goto :empty
set LOGDIR=%~dp0logs
if not exist "%LOGDIR%" mkdir "%LOGDIR%"
echo Middle log: %LOGDIR%\middle.log
udp_test.exe --virtual-local=0.0.0.0:50002 --virtual-peer=%PEER_IP%:51002 > "%LOGDIR%\middle.log" 2>&1
exit /b
:empty
echo No IP entered, aborted.
pause
