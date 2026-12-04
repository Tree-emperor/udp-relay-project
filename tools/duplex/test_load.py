import socket, subprocess, tempfile, zipfile, sys
from pathlib import Path
kit = Path(__file__).resolve().parents[2]/'crosslink/OMNeT-Duplex.zip'
samples = [bytes.fromhex(x) for x in Path(sys.argv[1]).read_text('utf-8-sig').splitlines() if x.strip()]
assert len(samples)==3
with tempfile.TemporaryDirectory() as d, socket.socket(2,2) as u:
    zipfile.ZipFile(kit).extractall(d)
    u.bind(('127.0.0.1',51002))
    u.settimeout(6)
    for mode in ('normal','early','bad','reject'):
        with subprocess.Popen([str(Path(d)/'Start.exe')],stdin=subprocess.PIPE,stdout=subprocess.PIPE) as p:
            try:
                p.stdin.write(b'\n'*4)
                p.stdin.close()
                for i,expected in enumerate(samples):
                    b,addr=u.recvfrom(100)
                    assert b==expected
                    ack=bytes([160,i,2,0,b[4],i+1,int(mode=='reject'),0,18 if i<2 else 0,9,1,2])
                    replies=[ack]
                    if i==2:
                        result=bytes([168,3,2,9,10,10,1,2,60])+b[8:67]+bytes([int(mode=='bad')])
                        replies=[ack,result] if mode!='early' else [result[:1]+b'\x02'+result[2:],ack[:1]+b'\x03'+ack[2:]]
                    for r in replies:
                        u.sendto(r.ljust(77,b'\0'),addr)
                    if mode=='reject': break
                success=mode in ('normal','early')
                assert (p.wait(6)==0)==success
                log=p.stdout.read()
                assert b'INTERFACE OK' in log and (b'DELIVERY PASS' in log)==success
                print(mode,'PASS')
            finally:
                if p.poll() is None: p.kill()
