@echo off
cd /d "%~dp0"
echo Node simulator (virtual): wait for "Node simulator", then start 02_middle.cmd.
echo Bind 127.0.0.1:51002, receive from middle at 127.0.0.1:50002.
udp_receiver.exe --side=virtual --local=127.0.0.1:51002 --peer=127.0.0.1:50002
pause
