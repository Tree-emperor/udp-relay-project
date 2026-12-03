@echo off
cd /d "%~dp0"
echo Middle: wait for the three channel lines, then start 03_dummy.cmd.
echo dummy 127.0.0.1:50000 / real 0.0.0.0:50001 / virtual 127.0.0.1:50002.
echo Press Ctrl+C here when finished. local elapsed is in ms.
udp_test.exe
pause
