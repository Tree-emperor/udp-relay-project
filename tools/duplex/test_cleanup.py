"""Run on an idle Windows test host, passing the packaged middlelayer EXE."""
import os, shutil, subprocess as sp, sys, time, uuid, psutil
from pathlib import Path

kit = Path(__file__).resolve().parents[2]/'crosslink/OMNeT/Start.exe'
root = Path(os.environ['LOCALAPPDATA'])/'OMNeT-Duplex'
for mode in ('live','unrelated','orphan'):
    folder = root / (('other-' if mode=='unrelated' else '')+uuid.uuid4().hex)
    folder.mkdir(parents=True)
    exe = shutil.copy(sys.argv[1],folder/'udp_test.exe')
    args = [str(exe),'--real-local=127.0.0.1:50001','--real-peer=127.0.0.1:51001',
            '--virtual-local=127.0.0.1:50002','--virtual-peer=127.0.0.1:51002']
    if mode=='live':
        live = sp.Popen(args,stdout=sp.DEVNULL)
        pid = live.pid
    else:
        pid = int(sp.check_output([sys.executable,'-c',
            'import subprocess as s,sys;print(s.Popen(sys.argv[1:],stdout=s.DEVNULL,stderr=s.DEVNULL).pid)',*args]))
    proc = psutil.Process(pid)
    try:
        time.sleep(.3)
        assert proc.net_connections(kind='udp')
        run = sp.run([str(kit)],input=b'\ninvalid\n\n',capture_output=True,timeout=15)
        assert proc.is_running()==(mode!='orphan'),run.stdout
        assert str(pid).encode() in run.stdout,run.stdout
        print(mode,'PASS')
    finally:
        if proc.is_running():
            proc.kill()
        proc.wait(5)
        Path(exe).unlink()
        folder.rmdir()
