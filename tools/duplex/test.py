import socket, subprocess, tempfile, zipfile, os
from pathlib import Path

kit = Path(__file__).resolve().parents[2] / 'crosslink/OMNeT-Duplex.zip'
with tempfile.TemporaryDirectory() as tmp, socket.socket(2,2) as udp:
    zipfile.ZipFile(kit).extractall(tmp)
    udp.bind(('127.0.0.1',51002))
    udp.settimeout(15)
    # V2.1 75 B 空口帧：B0~B14 协议字段 + 58 B 净业务 + CRC-16/CCITT-FALSE。
    body = bytes.fromhex('820107000000000003090005ff0000000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f202122232425262728292a2b2c2d2e2f303132333435363738393aea')
    reply = bytes.fromhex('820107000000000003090005ff0000393837363534333231302f2e2d2c2b2a292827262524232221201f1e1d1c1b1a191817161514131211100f0e0d0c0b0a09080706050403020100e1dc')
    path = Path(tmp)/'frame.bin'
    path.write_bytes(body)
    for value in (body.hex(' '),str(path)):
        p = subprocess.Popen(str(Path(tmp)/'Start.exe'),stdin=subprocess.PIPE,stdout=subprocess.PIPE)
        p.stdin.write(('\n2\n'+value+'\n\n\n').encode())
        p.stdin.flush()
        packet,addr = udp.recvfrom(100)
        assert packet == b'\x40\0'+body
        udp.sendto(b'\x80\0'+reply,addr)
        __import__('time').sleep(.4)
        p.stdin.close()
        assert p.wait(10)==0 and b'.bin' in p.stdout.read()
        root = Path(os.environ['LOCALAPPDATA'])/'OMNeT-Duplex'
        assert max(root.rglob('rx-*.bin'),key=lambda f:f.stat().st_mtime).read_bytes()==reply
        print('PASS')

