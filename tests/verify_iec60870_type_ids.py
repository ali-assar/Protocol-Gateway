"""Exercise scalar IEC 104 type encoders over the wire using a synthetic model.

The temporary map reuses integer and float model attributes to check protocol
encoding; it is not a proposed field address or semantic point map.
"""

import csv
import socket
import subprocess
import tempfile
import time
from pathlib import Path

root = Path(__file__).resolve().parents[1]

def unused_port():
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        return sock.getsockname()[1]

mms_port = unused_port()
iec104_port = unused_port()
by_type = {1: 'DemoIED/Demo/GGIO1.Ind1.stVal',
           3: 'DemoIED/Demo/GGIO1.IntIn1.stVal',
           13: 'DemoIED/Demo/GGIO1.AnIn1.mag.f'}
rows = []
for base, cp24, cp56 in [(1,2,30), (3,4,31), (5,6,32), (7,8,33),
                         (9,10,34), (11,12,35), (13,14,36), (15,16,37)]:
    source_path = by_type[1] if base == 1 else by_type[13] if base in (9,11,13) else by_type[3]
    rows.extend((source_path, kind, '100' if base == 9 else '') for kind in (base, cp24, cp56))
rows.append((by_type[13], 21, '100'))
expected_types = [kind for _, kind, _ in rows]
with tempfile.TemporaryDirectory() as tmp:
    map_path = Path(tmp) / 'map.csv'
    log_path = Path(tmp) / 'server.log'
    with map_path.open('w', newline='') as file:
        writer = csv.writer(file)
        writer.writerow(['iec_status_path','source','common_address','ioa','status_type_id','scale','iec101','iec104','enabled'])
        for i, (path, kind, scale) in enumerate(rows):
            writer.writerow([path,'iec61850',1,2001+i,kind,scale,1,1,1])

    with log_path.open('w') as log:
        proc = subprocess.Popen([str(root/'iec61850_csv_server'),str(root/'tests/fixtures/demo.icd'),str(mms_port),
                                 '--mms-bind','127.0.0.1','--no-goose-model','--ied','DemoIED','--ap','P1','--point-map',str(map_path),
                                 '--iec104-port',str(iec104_port),'--iec104-bind','127.0.0.1'],
                                cwd=root, stdout=log, stderr=subprocess.STDOUT)
        try:
            for _ in range(50):
                try:
                    sock = socket.create_connection(('127.0.0.1',iec104_port), timeout=.2)
                    break
                except OSError:
                    time.sleep(.1)
            else:
                raise RuntimeError('server did not listen: '+log_path.read_text()[-1000:])
            with sock:
                sock.settimeout(2)
                sock.sendall(bytes.fromhex('68 04 07 00 00 00'))  # STARTDT act
                def exact(count):
                    data = b''
                    while len(data) < count:
                        part = sock.recv(count-len(data))
                        if not part:
                            raise RuntimeError('connection closed')
                        data += part
                    return data
                def frame():
                    header = exact(2)
                    if len(header) != 2 or header[0] != 0x68:
                        raise RuntimeError(f'bad header {header.hex()}')
                    return exact(header[1])
                start = frame()
                if start != bytes.fromhex('0b 00 00 00'):
                    raise RuntimeError(f'bad STARTDT con {start.hex()}')
                sock.sendall(bytes.fromhex('68 0e 00 00 00 00 64 01 06 00 01 00 00 00 00 14'))
                found = []
                for _ in range(30):
                    data = frame()
                    if len(data) < 10 or data[0] & 1:
                        continue
                    receive_sequence = ((data[1] << 8) | data[0]) // 2 + 1
                    ack = receive_sequence * 2
                    sock.sendall(bytes([0x68, 0x04, 0x01, 0x00, ack & 0xff, ack >> 8]))
                    asdu = data[4:]
                    kind, cot = asdu[0], asdu[2] & 0x3f
                    if kind == 100 and cot == 10:
                        break
                    if cot == 20:
                        found.append(kind)
                else:
                    raise RuntimeError('no GI termination')
                assert found == expected_types, found
                print('IEC 104 GI returned type IDs:', found)
                # Commands are recognized but must be rejected by this read-only map.
                for send_sequence, (kind, ioa, command_value) in enumerate([(45,2001,1),(46,2002,2)], start=1):
                    control = bytes([send_sequence * 2, 0, (receive_sequence * 2) & 0xff,
                                     (receive_sequence * 2) >> 8])
                    asdu = bytes([kind,1,6,0,1,0,ioa & 0xff,(ioa >> 8) & 0xff,0,command_value])
                    sock.sendall(bytes([0x68,14]) + control + asdu)
                    for _ in range(10):
                        response = frame()
                        if len(response) < 10 or response[0] & 1:
                            continue
                        receive_sequence = ((response[1] << 8) | response[0]) // 2 + 1
                        response_asdu = response[4:]
                        if response_asdu[0] == kind:
                            assert response_asdu[2] & 0x40, response_asdu.hex()
                            assert response_asdu[2] & 0x3f == 47, response_asdu.hex()
                            break
                    else:
                        raise RuntimeError(f'no negative response for command type {kind}')
                print('IEC 104 command type IDs 45 and 46 correctly rejected without writable bindings')
        finally:
            proc.terminate()
            proc.wait(timeout=3)
