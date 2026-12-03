@echo off
cd /d "%~dp0"
set MIDDLE_IP=10.181.98.205
echo Node (virtual): bind 0.0.0.0:51002, send ACK/RESULT to %MIDDLE_IP%:50002
echo If the middle-layer PC IP changed, edit MIDDLE_IP above.
udp_receiver.exe --side=virtual --local=0.0.0.0:51002 --peer=%MIDDLE_IP%:50002 --quiet-ms=600000
pause
