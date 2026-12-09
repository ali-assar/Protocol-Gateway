#!/usr/bin/env python3
"""Exercise Modbus TCP MBAP reads and reconnect through the real host gateway."""

import csv
from pathlib import Path
import socket
import subprocess
import tempfile
import threading
import time


ROOT = Path(__file__).resolve().parents[1]
BIN = ROOT / "iec61850_csv_server"
CID = ROOT / "tests/fixtures/demo.icd"


def receive_exact(connection, count):
    result = bytearray()
    while len(result) < count:
        chunk = connection.recv(count - len(result))
        if not chunk:
            raise EOFError("connection closed")
        result.extend(chunk)
    return bytes(result)


class Relay:
    def __init__(self):
        self.listener = socket.socket()
        self.listener.bind(("127.0.0.1", 0))
        self.listener.listen(5)
        self.listener.settimeout(0.5)
        self.port = self.listener.getsockname()[1]
        self.stop = threading.Event()
        self.requests = []
        self.connections = 0
        self.thread = threading.Thread(target=self.run, daemon=True)

    def run(self):
        try:
            while not self.stop.is_set():
                try:
                    connection, _ = self.listener.accept()
                except socket.timeout:
                    continue
                self.connections += 1
                with connection:
                    connection.settimeout(2)
                    try:
                        while not self.stop.is_set():
                            header = receive_exact(connection, 7)
                            length = int.from_bytes(header[4:6], "big")
                            pdu = receive_exact(connection, length - 1)
                            self.requests.append((header, pdu))
                            if self.connections == 1:
                                break  # force the gateway's reconnect path
                            assert header[2:4] == b"\x00\x00"
                            assert header[6] == 1
                            assert pdu == b"\x02\x00\x00\x00\x01"
                            response = header[:4] + b"\x00\x04" + header[6:7] + b"\x02\x01\x01"
                            connection.sendall(response)
                    except (EOFError, OSError):
                        pass
        finally:
            self.listener.close()


def main():
    assert BIN.exists(), "run make native first"
    with socket.socket() as free:
        free.bind(("127.0.0.1", 0))
        mms_port = free.getsockname()[1]
    relay = Relay()
    relay.thread.start()
    with tempfile.TemporaryDirectory() as tmp:
        point_map = Path(tmp) / "points.csv"
        with point_map.open("w", newline="") as file:
            writer = csv.writer(file)
            writer.writerow([
                "iec_status_path", "source", "common_address", "ioa", "status_type_id",
                "iec101", "iec104", "enabled", "modbus_type", "modbus_address", "modbus_device_id"
            ])
            writer.writerow([
                "DemoIED/Demo/GGIO1.Ind1.stVal", "modbus", 1, 1002, 1,
                1, 1, 1, "discrete_input", 1, 1
            ])
            # A CSV may contain the other source's rows; they must not block this source.
            writer.writerow([
                "DemoIED/Demo/GGIO1.Ind2.stVal", "spa", 1, 1003, 1,
                1, 1, 1, "", "", ""
            ])

        proc = subprocess.Popen([
            str(BIN), str(CID), str(mms_port), "--ied", "DemoIED", "--ap", "P1",
            "--point-map", str(point_map), "--fieldbus", "modbus",
            "--modbus-tcp", "127.0.0.1", "--modbus-port", str(relay.port),
            "--mms-bind", "127.0.0.1", "--no-goose-model"
        ], cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        try:
            deadline = time.monotonic() + 8
            while time.monotonic() < deadline and len(relay.requests) < 3 and proc.poll() is None:
                time.sleep(0.1)
        finally:
            proc.terminate()
            output, _ = proc.communicate(timeout=5)
            relay.stop.set()
            relay.thread.join(timeout=3)
        assert len(relay.requests) >= 3, f"expected retry and successful reads; got {relay.requests}\n{output[-2000:]}"
        assert relay.connections >= 2, "gateway did not reconnect"
        assert "Modbus TCP: connected" in output, output[-2000:]
        assert "MMS server listening" in output, output[-2000:]
        print(f"Modbus TCP read/reconnect OK: {len(relay.requests)} requests on {relay.connections} connections")


if __name__ == "__main__":
    main()
