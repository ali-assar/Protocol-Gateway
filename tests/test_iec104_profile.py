"""Verify a nondefault IEC 104 COT/CA/IOA profile over TCP."""
import socket
import subprocess
import tempfile
import time
from pathlib import Path

root = Path(__file__).resolve().parents[1]
with socket.socket() as free:
    free.bind(('127.0.0.1', 0))
    port = free.getsockname()[1]
with socket.socket() as free:
    free.bind(('127.0.0.1', 0))
    mms_port = free.getsockname()[1]
with tempfile.TemporaryDirectory() as tmp:
    csv = Path(tmp) / 'points.csv'
    csv.write_text('iec_status_path,source,common_address,ioa,iec104_ca,iec104_ioa,status_type_id,iec104,iec101,enabled\n'
                   'DemoIED/Demo/GGIO1.Ind1.stVal,iec61850,1,1002,2,1234,1,1,0,1\n')
    log = Path(tmp) / 'server.log'

    with log.open('w') as out:
        proc = subprocess.Popen([str(root / 'iec61850_csv_server'), str(root / 'tests/fixtures/demo.icd'), str(mms_port),
                                 '--ied', 'DemoIED', '--ap', 'P1', '--mms-bind', '127.0.0.1', '--no-goose-model',
                                 '--point-map', str(csv), '--iec104-bind', '127.0.0.1',
                                 '--iec104-port', str(port), '--iec104-cot-len', '1',
                                 '--iec104-ca-len', '1', '--iec104-ioa-len', '2',
                                 '--iec104-k', '4', '--iec104-w', '2', '--iec104-t1', '8',
                                 '--iec104-t2', '4'], cwd=root, stdout=out, stderr=subprocess.STDOUT)
        try:
            for _ in range(50):
                try:
                    conn = socket.create_connection(('127.0.0.1', port), timeout=.3)
                    break
                except OSError:
                    time.sleep(.1)
            else:
                raise AssertionError('IEC 104 failed to listen: ' + log.read_text()[-500:])
            with conn:
                conn.settimeout(3)
                def exact(n):
                    data = b''
                    while len(data) < n:
                        part = conn.recv(n - len(data))
                        if not part:
                            raise AssertionError('connection closed')
                        data += part
                    return data
                def frame():
                    head = exact(2)
                    assert head[0] == 0x68
                    return exact(head[1])
                conn.sendall(bytes.fromhex('68 04 07 00 00 00'))
                assert frame() == bytes.fromhex('0b 00 00 00')
                # ASDU: type 100, VSQ 1, one-byte COT 6, one-byte CA 2, two-byte IOA 0, QOI 20.
                asdu = bytes([100, 1, 6, 2, 0, 0, 20])
                conn.sendall(bytes([0x68, 4 + len(asdu), 0, 0, 0, 0]) + asdu)
                got = False
                for _ in range(8):
                    data = frame()
                    if len(data) < 7 or data[0] & 1:
                        continue
                    response = data[4:]
                    if response[0] == 1 and response[2] == 20:
                        assert response[3] == 2, response.hex()
                        assert int.from_bytes(response[4:6], 'little') == 1234, response.hex()
                        got = True
                        break
                assert got, 'no point in GI response'
                print('IEC 104 nondefault 1-byte COT/CA, 2-byte IOA profile OK')
        finally:
            proc.terminate()
            proc.wait(timeout=4)
