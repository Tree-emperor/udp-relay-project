import socket, subprocess, tempfile, zipfile, os
from pathlib import Path

kit = Path(__file__).resolve().parents[2] / 'crosslink/OMNeT-Duplex.zip'
with tempfile.TemporaryDirectory() as tmp, socket.socket(2,2) as udp:
    zipfile.ZipFile(kit).extractall(tmp)
    udp.bind(('127.0.0.1',51002))
    udp.settimeout(15)
    body = bytes(range(74))+b'\xff'
    path = Path(tmp)/'frame.bin'
    path.write_bytes(body)
    for value in (body.hex(' '),str(path)):
        p = subprocess.Popen(str(Path(tmp)/'Start.exe'),stdin=subprocess.PIPE,stdout=subprocess.PIPE)
        p.stdin.write(('\n'+value+'\n\n\n').encode())
        p.stdin.close()
        packet,addr = udp.recvfrom(100)
        assert packet == b'\x40\0'+body
        udp.sendto(b'\x80\0'+body[::-1],addr)
        assert p.wait(10)==0 and b'RX 10/000' in p.stdout.read()
        root = Path(os.environ['LOCALAPPDATA'])/'OMNeT-Duplex'
        assert max(root.rglob('rx75.bin'),key=lambda f:f.stat().st_mtime).read_bytes()==body[::-1]
        print('PASS')
