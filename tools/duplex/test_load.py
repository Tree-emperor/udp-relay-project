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
            send('\n3')
            for sample in samples:
                b,addr=u.recvfrom(100)
                assert b==sample
            send('2')
            # 节点侧报文同样带 CRC-16/CCITT-FALSE（B0~B72，B73~B74 高字节在前）。
            for frame in [
                bytes.fromhex('a00002001501000012000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000f1e2'),
                bytes.fromhex('a8010203090900053a41414141414141414141414141414141414141414141414141414141414141414141414141414141a1a2a3a4a5a6a7a8a9aaabacadaeafb042000000000000000000723f'),
                bytes.fromhex('8002820107000000000003090005ff0000414141414141414141414141414141414141414141414141414141414141414141414141414141414141414141414141414141414141414141418c04'),
            ]:
                u.sendto(frame,addr)
            time.sleep(.6)
            out=(Path(d)/'out').read_bytes()
            assert b'ACK ' in out and b'RESULT ' in out and b'.bin' in out
            send('ff'*75)
            assert u.recv(100)==b'\x40\x03'+b'\xff'*75
            send('3')
            for i,sample in enumerate(samples):
                b=u.recv(100)
                assert b[1]==4+i and b[4]==sample[4]+1
            examples=[bytes.fromhex(line) for line in (Path(d)/'Samples.txt').read_text('utf-8-sig').splitlines() if len(line.split()) in (75,77)]
            assert examples[:3]==samples and len(examples)==6
            send('1')
            send('invalid')
            send('40'+samples[0][1:].hex())
            send('080001'+samples[0][3:].hex())
            for i,frame in enumerate(examples):
                if i: send('1' if i<3 else '2')
                send(frame.hex(' '))
                expected=(bytes([frame[0],7+i])+frame[2:]) if i<3 else bytes([64,7+i])+frame
                assert u.recv(100)==expected
            path=Path(d)/'custom.bin'
            custom=bytes.fromhex('1fff02001b')+samples[2][5:]
            path.write_bytes(custom)
            send('1'); send(str(path))
            assert u.recv(100)==bytes([24,13])+custom[2:]
            send('3')
            for i,sample in enumerate(samples):
                b=u.recv(100)
                assert b[1]==14+i and b[4]==sample[4]+3
            print('six examples + manual binary + invalid input + ID collision PASS')
            send('q'); p.stdin.close()
            assert p.wait(5)==0
            print('switch + unsolicited RX + no ACK + continuity PASS')
        finally:
            if p.poll() is None:
                p.kill()
                print((Path(d)/'out').read_bytes()[-400:])
