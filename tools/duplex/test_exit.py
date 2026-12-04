"""Windows lifecycle regression test (requires psutil)."""
import ctypes
import socket
import subprocess as sp
import sys
import tempfile
import zipfile
from pathlib import Path
import psutil

# Send events only to the private console created for this test.
if len(sys.argv) == 3:
    k = ctypes.windll.kernel32
    k.FreeConsole()
    assert k.AttachConsole(int(sys.argv[2]))
    if sys.argv[1] == 'interrupt':
        k.SetConsoleCtrlHandler(None, True)
        assert k.GenerateConsoleCtrlEvent(0, 0)
    else:
        window = k.GetConsoleWindow()
        assert window
        k.FreeConsole()
        assert ctypes.windll.user32.PostMessageW(window, 0x10, 0, 0)
    sys.exit()

kit = Path(__file__).resolve().parents[2] / 'crosslink/OMNeT-Duplex.zip'
with tempfile.TemporaryDirectory() as tmp, socket.socket(2,2) as peer:
    zipfile.ZipFile(kit).extractall(tmp)
    peer.bind(('127.0.0.1',51002))
    peer.settimeout(15)
    for mode in ('normal','kill','script','interrupt','close'):
        si = sp.STARTUPINFO()
        si.dwFlags |= sp.STARTF_USESHOWWINDOW
        p = sp.Popen(str(Path(tmp)/'Start.exe'),stdin=sp.PIPE,stdout=sp.DEVNULL,
                     stderr=sp.DEVNULL, creationflags=sp.CREATE_NEW_CONSOLE,startupinfo=si)
        try:
            p.stdin.write(b'\n2\n'+b'ab'*75+b'\n\n')
            p.stdin.flush()
            data,addr = peer.recvfrom(100)
            children = psutil.Process(p.pid).children(recursive=True)
            script = next(c for c in children if c.name().lower()=='powershell.exe')
            ports = {50000,50001,50002} | {c.laddr.port for c in script.net_connections(kind='udp')}
            assert len(ports)>=4
            if mode=='normal':
                peer.sendto(b'\x80\0'+data[2:],addr)
                p.stdin.close()
            elif mode=='kill':
                p.kill()
            elif mode=='script':
                script.kill()
            else:
                sp.run([sys.executable,__file__,mode,str(p.pid)],check=True)
            p.wait(10)
            assert not psutil.wait_procs(children,timeout=3)[1]
            for port in ports:
                with socket.socket(2,2) as check:
                    check.setsockopt(socket.SOL_SOCKET,socket.SO_EXCLUSIVEADDRUSE,1)
                    check.bind(('127.0.0.1',port))
            print(mode,'PASS')
        finally:
            if p.poll() is None:
                p.kill()
                p.wait()
            p.stdin.close()

