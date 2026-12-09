#!/usr/bin/env python3
"""Exercise IEC 104 and MMS controls with simulated Modbus TCP and RTU relays."""

import csv
import os
import pty
import select
import tty
from pathlib import Path
import socket
import subprocess
import tempfile
import threading
import time

from test_remote_controls import ControlMaster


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
        self.drop_next_write = False
        self.value = 0
        self.thread = threading.Thread(target=self.run, daemon=True)

    def exchange(self, pdu):
        if pdu == b"\x02\x00\x00\x00\x01":
            self.reads += 1
            response = bytes([2, 1, self.value])
        elif pdu == b"\x01\x00\x01\x00\x01":
            response = bytes([1, 1, self.value])
        elif len(pdu) == 5 and pdu[:3] == b"\x05\x00\x01":
            self.writes.append(pdu)
            if self.drop_next_write:
                self.drop_next_write = False
                return None
            self.value = 1 if pdu[3:] == b"\xff\x00" else 0
            response = pdu
        else:
            raise AssertionError(f"unexpected Modbus PDU {pdu.hex()}")
        return response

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
                            response = self.exchange(pdu)
                            if response is None:
                                continue
                            connection.sendall(header[:4] + (len(response) + 1).to_bytes(2, "big") +
                                               header[6:7] + response)
                    except (EOFError, OSError):
                        pass
        finally:
            self.listener.close()


def crc(data):
    value = 0xFFFF
    for byte in data:
        value ^= byte
        for _ in range(8):
            value = (value >> 1) ^ (0xA001 if value & 1 else 0)
    return value.to_bytes(2, "little")


class SerialRelay(Relay):
    def __init__(self):
        self.master, self.slave = pty.openpty()
        tty.setraw(self.slave)
        self.path = os.ttyname(self.slave)
        self.stop = threading.Event()
        self.reads = 0
        self.writes = []
        self.drop_next_write = False
        self.value = 0
        self.thread = threading.Thread(target=self.run, daemon=True)

    def run(self):
        buffer = bytearray()
        try:
            while not self.stop.is_set():
                if not select.select([self.master], [], [], 0.2)[0]:
                    continue
                buffer.extend(os.read(self.master, 256))
                while len(buffer) >= 8:
                    packet = bytes(buffer[:8])
                    del buffer[:8]
                    assert packet[-2:] == crc(packet[:-2]), packet.hex()
                    pdu = self.exchange(packet[1:-2])
                    if pdu is not None:
                        response = packet[:1] + pdu
                        os.write(self.master, response + crc(response))
        finally:
            os.close(self.master)
            os.close(self.slave)


def unused_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def frame(sock):
    header = exact(sock, 2)
    if header[0] != 0x68:
        raise RuntimeError(f"bad IEC 104 header {header.hex()}")
    return exact(sock, header[1])


def check_transport(transport):
    relay = Relay() if transport == "TCP" else SerialRelay()
    options = ["--modbus-tcp", "127.0.0.1", "--modbus-port", str(relay.port)] if transport == "TCP" else [
        "--serial", relay.path, "--modbus-baud", "9600"]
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
                                     *options, "--iec-command-timeout-ms", "2200",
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
                # Exercise the separate local MMS ingress against the same physical binding.
                result = subprocess.run([ROOT / "build/mms_site_fixture", "mms", str(mms_port),
                                         "DemoIEDDemo/GGIO1.SPCSO1", "0"],
                                        capture_output=True, text=True, timeout=12)
                assert result.returncode == 0, result.stdout + result.stderr
                until = time.monotonic() + 5
                while relay.value and time.monotonic() < until:
                    time.sleep(0.05)
                assert relay.writes == [bytes.fromhex("05 00 01 ff 00"), bytes.fromhex("05 00 01 00 00")]
                assert relay.value == 0
                # A missing write reply must not cause repeated operations.
                relay.drop_next_write = True
                control = ControlMaster(iec104_port)
                try:
                    control.command(1108, 1, False)
                    control.confirmation(1108, 7)
                    control.confirmation(1108, 10, negative=True)
                finally:
                    control.close()
                assert relay.writes.count(bytes.fromhex("05 00 01 ff 00")) == 2, relay.writes
                assert relay.value == 0
                print(f"IEC 104 and local MMS -> Modbus {transport}: write, readback and timeout OK")
            except Exception as error:
                raise AssertionError(f"{error}\nGateway log tail:\n{log_file.read_text()[-3000:]}") from error
            finally:
                proc.terminate()
                proc.wait(timeout=5)
                relay.stop.set()
                relay.thread.join(timeout=3)


if __name__ == "__main__":
    check_transport("TCP")
    check_transport("RTU")
