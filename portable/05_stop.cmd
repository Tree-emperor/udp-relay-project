@echo off
cd /d "%~dp0"
echo Stopping all test processes...
for %%P in (udp_test.exe udp_receiver.exe udp_sender.exe dummysystem.exe mockpeer.exe) do taskkill /IM %%P /T /F >nul 2>&1
echo Done. Ports 50000 / 50001 / 50002 / 51002 should be free now.
