@echo off
cd /d "%~dp0"
echo Sequenced commands. Each --seq-base must be unique across this batch.
echo 1/4 SNR + delay config (18 records)
udp_sender.exe --kind=config --batch=1 --count=1 --seq-base=0 --timeout-ms=2500
echo 2/4 cluster config (18 nodes / 3 clusters)
udp_sender.exe --kind=cluster --batch=2 --nodes=18 --clusters=3 --count=1 --seq-base=1 --timeout-ms=2500
echo 3/4 per-link config (18 packets / 306 links)
udp_sender.exe --kind=config --mode=per-link --all-links=1 --batch=3 --interval-ms=20 --seq-base=2 --timeout-ms=4000
echo 4/4 payload inject (ACK + RESULT + byte compare)
udp_sender.exe --kind=inject --batch=25 --src=22 --dst=8 --count=1 --seq-base=20 --timeout-ms=2500
pause
