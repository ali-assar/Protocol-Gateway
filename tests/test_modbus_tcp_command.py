#!/usr/bin/env python3
"""Exercise an IEC 104 command, Modbus TCP write, and relay readback on localhost."""

import csv
from pathlib import Path
import socket
import subprocess
import tempfile
import threading
import time


ROOT = Path(__file__).resolve().parents[1]


def exact(sock, count):
    data = b""
    while len(data) < count:
        part = sock.recv(count - len(data))
        if not part:
            raise EOFError("connection closed")
        data += part
    return data


class Relay:
    def __init__(self, host="127.0.0.1"):
        self.listener = socket.socket()
        self.listener.bind((host, 0))
        self.listener.listen()
        self.listener.settimeout(0.2)
        self.port = self.listener.getsockname()[1]
        self.stop = threading.Event()
        self.reads = 0
        self.writes = []
        self.value = 0
        self.thread = threading.Thread(target=self.run, daemon=True)

    def run(self):
        try:
            while not self.stop.is_set():
                try:
                    connection, _ = self.listener.accept()
                except socket.timeout:
                    continue
                with connection:
                    connection.settimeout(2)
                    try:
                        while not self.stop.is_set():
                            header = exact(connection, 7)
                            pdu = exact(connection, int.from_bytes(header[4:6], "big") - 1)
                            if pdu == b"\x02\x00\x00\x00\x01":
                                self.reads += 1
                                response = bytes([2, 1, self.value])
                            elif pdu == b"\x01\x00\x01\x00\x01":
                                response = bytes([1, 1, self.value])
                            elif len(pdu) == 5 and pdu[:3] == b"\x05\x00\x01":
                                self.writes.append(pdu)
                                self.value = 1 if pdu[3:] == b"\xff\x00" else 0
                                response = pdu
                            else:
                                raise AssertionError(f"unexpected Modbus PDU {pdu.hex()}")
                            connection.sendall(header[:4] + (len(response) + 1).to_bytes(2, "big") +
                                               header[6:7] + response)
                    except (EOFError, OSError):
                        pass
        finally:
            self.listener.close()


def unused_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def frame(sock):
    header = exact(sock, 2)
    if header[0] != 0x68:
        raise RuntimeError(f"bad IEC 104 header {header.hex()}")
    return exact(sock, header[1])


def main():
    relay = Relay()
    relay.thread.start()
    mms_port, iec104_port = unused_port(), unused_port()
    with tempfile.TemporaryDirectory() as tmp:
        map_file = Path(tmp) / "writable.csv"
        log_file = Path(tmp) / "gateway.log"
        with map_file.open("w", newline="") as file:
            writer = csv.writer(file)
            writer.writerow(["iec_status_path", "iec_control_path", "source", "common_address", "ioa",
                             "status_type_id", "command_type_id", "iec101", "iec104", "enabled", "cdc",
                             "modbus_type", "modbus_address", "modbus_device_id",
                             "command_modbus_type", "command_modbus_address"])
            writer.writerow(["DemoIED/Demo/GGIO1.SPCSO1.stVal",
                             "DemoIED/Demo/GGIO1.SPCSO1.Oper.ctlVal", "modbus", 1, 1108,
                             1, 45, 1, 1, 1, "SPC", "discrete_input", 1, 1, "coil", 2])

        with log_file.open("w") as log:
            proc = subprocess.Popen([str(ROOT / "iec61850_csv_server"), str(ROOT / "tests/fixtures/demo.icd"),
                                     str(mms_port), "--ied", "DemoIED", "--ap", "P1",
                                     "--point-map", str(map_file), "--fieldbus", "modbus",
                                     "--modbus-tcp", "127.0.0.1", "--modbus-port", str(relay.port),
                                     "--iec104-bind", "127.0.0.1", "--iec104-port", str(iec104_port), "--mms-bind", "127.0.0.1", "--no-goose-model"],
                                    cwd=ROOT, stdout=log, stderr=subprocess.STDOUT)
            try:
                deadline = time.monotonic() + 6
                while time.monotonic() < deadline:
                    if relay.reads and proc.poll() is None:
                        try:
                            client = socket.create_connection(("127.0.0.1", iec104_port), timeout=0.2)
                            break
                        except OSError:
                            pass
                    time.sleep(0.1)
                else:
                    raise RuntimeError("gateway did not poll relay and open IEC 104")
                with client:
                    client.settimeout(12)
                    client.sendall(bytes.fromhex("68 04 07 00 00 00"))
                    assert frame(client) == bytes.fromhex("0b 00 00 00")
                    time.sleep(0.4)  # let the bridge record the initial zero readback
                    command = bytes.fromhex("2d 01 06 00 01 00 54 04 00 01")
                    client.sendall(bytes.fromhex("68 0e 00 00 00 00") + command)
                    confirmations = []
                    for _ in range(30):
                        packet = frame(client)
                        if len(packet) < 10 or packet[0] & 1:
                            continue
                        sequence = ((packet[1] << 8) | packet[0]) // 2 + 1
                        ack = sequence * 2
                        client.sendall(bytes([0x68, 4, 1, 0, ack & 255, ack >> 8]))
                        asdu = packet[4:]
                        if asdu[0] == 45:
                            assert not (asdu[2] & 0x40), f"negative command reply {asdu.hex()}"
                            confirmations.append(asdu[2] & 0x3f)
                            if confirmations[-1] == 10:
                                break
                    assert confirmations == [7, 10], confirmations
                    assert relay.writes == [bytes.fromhex("05 00 01 ff 00")], relay.writes
                    assert relay.value == 1 and relay.reads >= 2
                    print("IEC 104 type 45 -> Modbus TCP FC5 -> changed readback -> positive ACT_TERM OK")
            except Exception as error:
                raise AssertionError(f"{error}\nGateway log tail:\n{log_file.read_text()[-3000:]}") from error
            finally:
                proc.terminate()
                proc.wait(timeout=5)
                relay.stop.set()
                relay.thread.join(timeout=3)


if __name__ == "__main__":
    main()
