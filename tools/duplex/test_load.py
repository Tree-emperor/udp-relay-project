import socket, subprocess, tempfile, zipfile, sys, time
from pathlib import Path
kit = Path(__file__).resolve().parents[2]/'crosslink/OMNeT-Duplex.zip'
samples = [bytes.fromhex(x) for x in Path(sys.argv[1]).read_text('utf-8-sig').splitlines() if x.strip()]
with tempfile.TemporaryDirectory() as d, socket.socket(2,2) as u:
    zipfile.ZipFile(kit).extractall(d)
    u.bind(('127.0.0.1',51002))
    u.settimeout(6)
    with open(Path(d)/'out','wb') as log, subprocess.Popen([str(Path(d)/'Start.exe')],stdin=subprocess.PIPE,stdout=log) as p:
        def send(text):
            p.stdin.write((text+'\n').encode()); p.stdin.flush()
        try:
            send('\n1')
            for sample in samples:
                b,addr=u.recvfrom(100)
                assert b==sample
            send('2')
            for frame in [bytes([160,0,2,0,21,1,0,0,18]),bytes([168,1,2,9,10,10,1,2,60]),bytes([128,2])]:
                u.sendto(frame.ljust(77,b'\0'),addr)
            time.sleep(.6)
            out=(Path(d)/'out').read_bytes()
            assert b'ACK ' in out and b'RESULT ' in out and b'.bin' in out
            send('ff'*75)
            assert u.recv(100)==b'\x40\x03'+b'\xff'*75
            send('1')
            for i,sample in enumerate(samples):
                b=u.recv(100)
                assert b[1]==4+i and b[4]==sample[4]+1
            send('q'); p.stdin.close()
            assert p.wait(5)==0
            print('switch + unsolicited RX + no ACK + continuity PASS')
        finally:
            if p.poll() is None:
                p.kill()
                print((Path(d)/'out').read_bytes()[-400:])
