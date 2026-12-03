@echo off
cd /d "%~dp0"
set PEER_IP=
set /p PEER_IP=Enter virtual-node PC IP (peer): 
if "%PEER_IP%"=="" goto :empty
echo Middle: dummy 127.0.0.1:50000 / real 0.0.0.0:50001 / virtual 0.0.0.0:50002
echo Virtual peer = %PEER_IP%:51002
udp_test.exe --virtual-local=0.0.0.0:50002 --virtual-peer=%PEER_IP%:51002
pause
exit /b
:empty
echo No IP entered, aborted.
pause
