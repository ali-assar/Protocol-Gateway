"""Exercise MMS reports, fallback reads, IEC outputs and restart replay on localhost."""

import csv
import json
import os
from pathlib import Path
import pty
import select
import socket
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time
import tty

ROOT = Path(__file__).resolve().parents[1]
GATEWAY = ROOT / "iec61850_csv_server"
FIXTURE = ROOT / "build/mms_site_fixture"
VALUE = "TestLD/LLN0.State.stVal"
QUALITY = "TestLD/LLN0.State.q"
TIME = "TestLD/LLN0.State.t"


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def wait_until(predicate, label, timeout=12):
    until = time.monotonic() + timeout
    while time.monotonic() < until:
        result = predicate()
        if result:
            return result
        time.sleep(0.05)
    raise AssertionError(label)


class Master104:
    def __init__(self, port):
        self.socket = socket.create_connection(("127.0.0.1", port), timeout=1)
        self.received = 0
        self.sent = 0
        self.socket.sendall(bytes.fromhex("68 04 07 00 00 00"))
        assert self.frame() == bytes.fromhex("0b 00 00 00")

    def read(self, count):
        data = bytearray()
        while len(data) < count:
            more = self.socket.recv(count - len(data))
            if not more:
                raise EOFError("IEC 104 closed")
            data.extend(more)
        return bytes(data)

    def frame(self):
        head = self.read(2)
        assert head[0] == 0x68, head
        return self.read(head[1])

    def status(self, deadline):
        while time.monotonic() < deadline:
            self.socket.settimeout(max(0.05, deadline - time.monotonic()))
            frame = self.frame()
            if frame[0] & 1:
                if frame == bytes.fromhex("43 00 00 00"):
                    self.socket.sendall(bytes.fromhex("68 04 83 00 00 00"))
                continue
            self.received = int.from_bytes(frame[:2], "little") + 2
            self.socket.sendall(b"\x68\x04\x01\x00" + self.received.to_bytes(2, "little"))
            asdu = frame[4:]
            if asdu[0] in (1, 30) and len(asdu) >= 10:
                return (int.from_bytes(asdu[6:9], "little"), asdu[9] & 1, asdu[9] & 0xFE, asdu[2] & 0x3F)
        raise AssertionError("IEC 104 status deadline")

    def expect(self, predicate, timeout=8):
        until = time.monotonic() + timeout
        skipped = []
        try:
            while time.monotonic() < until:
                entry = self.status(until)
                if predicate(entry):
                    return entry
                skipped.append(entry)
        except TimeoutError:
            pass
        raise AssertionError(f"IEC 104 event not received; saw {skipped}")

    def interrogation(self):
        asdu = bytes.fromhex("64 01 06 00 01 00 00 00 00 14")
        control = self.sent.to_bytes(2, "little") + self.received.to_bytes(2, "little")
        self.sent += 2
        self.socket.sendall(bytes([0x68, len(control) + len(asdu)]) + control + asdu)

    def close(self):
        self.socket.close()


def serial_pair(stopped):
    a, sa = pty.openpty()
    b, sb = pty.openpty()
    tty.setraw(sa)
    tty.setraw(sb)

    def relay():
        while not stopped.is_set():
            readable, _, _ = select.select([a, b], [], [], 0.1)
            for fd in readable:
                try:
                    data = os.read(fd, 4096)
                    if data:
                        os.write(b if fd == a else a, data)
                except OSError:
                    return

    thread = threading.Thread(target=relay, daemon=True)
    thread.start()
    return os.ttyname(sa), os.ttyname(sb), (a, sa, b, sb), thread


def main():
    with tempfile.TemporaryDirectory() as work:
        work = Path(work)
        processes = []
        files = []
        stopped = threading.Event()
        client = None
        serial_a, serial_b, fds, relay = serial_pair(stopped)

        def spawn(name, command, **options):
            output = (work / f"{name}.log").open("w+")
            files.append(output)
            proc = subprocess.Popen(command, stdout=output, stderr=subprocess.STDOUT, text=True, **options)
            processes.append(proc)
            return proc

        def update(proc, lines):
            proc.stdin.write(lines)
            proc.stdin.flush()

        try:
            a_port, b_port, out_port = free_port(), free_port(), free_port()
            a = spawn("a", [FIXTURE, str(a_port)], stdin=subprocess.PIPE)
            b = spawn("b", [FIXTURE, str(b_port)], stdin=subprocess.PIPE)
            wait_until(lambda: all("READY" in (work / f"{name}.log").read_text() for name in ("a", "b")),
                       "IED fixtures not ready")
            config = work / "sources.json"
            journal = work / "events.db"
            diagnostics = work / "health.json"
            config.write_text(json.dumps({
                "journal": str(journal), "diagnostics": str(diagnostics),
                "ieds": [{"alias": "report", "host": "127.0.0.1", "port": a_port,
                          "poll_ms": 100, "rcb": "TestLD/LLN0.BR.Events"},
                         {"alias": "poll", "host": "127.0.0.1", "port": b_port,
                          "poll_ms": 100}],
            }))
            browse = subprocess.run([GATEWAY, "--mms-inventory", config], check=True,
                                    capture_output=True, text=True, timeout=8)
            discovered = list(csv.DictReader(browse.stdout.splitlines()))
            assert {(row["ied_alias"], row["iec_status_path"]) for row in discovered} == {
                ("report", VALUE), ("poll", VALUE),
            }, discovered
            assert all(row["enabled"] == "0" and not row["ioa"] for row in discovered)
            assert not diagnostics.exists() and not journal.exists()

            scd = work / "test.scd"
            scd.write_text("""<SCL xmlns="http://www.iec.ch/61850/2003/SCL">
              <Communication><SubNetwork><ConnectedAP iedName="Test" apName="AP1">
              <Address><P type="IP">192.0.2.21</P></Address></ConnectedAP></SubNetwork></Communication>
              <IED name="Test"><AccessPoint name="AP1"><Server><LDevice inst="LD">
              <LN0 lnClass="LLN0"><DataSet name="Events"><FCDA ldInst="LD" lnClass="LLN0"
              doName="State" daName="stVal" fc="ST"/></DataSet></LN0>
              </LDevice></Server></AccessPoint></IED></SCL>""")
            drafts = work / "draft"
            subprocess.run([sys.executable, ROOT / "tools/scd_inventory.py", scd, drafts],
                           check=True, capture_output=True, timeout=5)
            draft_sources = json.loads((drafts / "mms-sources.draft.json").read_text())
            assert draft_sources["ieds"] == [{"alias": "Test:AP1", "host": "192.0.2.21"}]
            draft_points = list(csv.DictReader((drafts / "mms-points.draft.csv").read_text().splitlines()))
            assert len(draft_points) == 1 and draft_points[0]["iec_status_path"] == VALUE
            assert draft_points[0]["enabled"] == "0" and not draft_points[0]["ioa"]

            mapping = work / "points.csv"
            with mapping.open("w", newline="") as file:
                writer = csv.writer(file)
                writer.writerow(("iec_status_path", "source", "ied_alias", "remote_fc",
                                 "iec_quality_path", "iec_timestamp_path", "common_address", "ioa",
                                 "status_type_id", "iec101", "iec104", "enabled"))
                writer.writerow((VALUE, "mms", "report", "ST", QUALITY, TIME, 1, 100, 1, 1, 1, 1))
                writer.writerow((VALUE, "mms", "poll", "ST", QUALITY, TIME, 1, 101, 1, 1, 1, 1))
                writer.writerow(("@comm_lost", "mms", "report", "", "", "", 1, 102, 1, 1, 1, 1))

            args = [GATEWAY, "--concentrator", "--mms-sources", config, "--point-map", mapping,
                    "--iec104-bind", "127.0.0.1", "--iec104-port", str(out_port),
                    "--iec101-serial", serial_a, "--iec101-parity", "N"]
            subprocess.run([*args, "--validate"], check=True, capture_output=True, timeout=5)
            assert not journal.exists()
            gateway = spawn("gateway", args)
            spawn("serial", [FIXTURE, "serial", serial_b])

            def health():
                return json.loads(diagnostics.read_text())["ieds"] if diagnostics.exists() else {}

            wait_until(lambda: health().get("report", {}).get("reporting") and
                       health().get("poll", {}).get("connected"), "MMS reports and reads did not start")

            def connect():
                try:
                    return Master104(out_port)
                except OSError:
                    return None

            client = wait_until(connect, "IEC 104 unable to connect")
            client.interrogation()
            statuses = set()
            until = time.monotonic() + 6
            while statuses != {100, 101, 102}:
                ioa, value, quality, cause = client.status(until)
                if cause == 20:
                    assert value == 0 and quality == 0, (ioa, value, quality)
                    statuses.add(ioa)

            update(a, "1\n0\n")
            assert client.expect(lambda x: x[0] == 100 and x[1] == 1 and x[3] == 3)[2] == 0
            assert client.expect(lambda x: x[0] == 100 and x[1] == 0 and x[3] == 3)[2] == 0
            update(b, "1\n")
            assert client.expect(lambda x: x[0] == 101 and x[1] == 1 and x[3] == 3)[2] == 0

            def serial_transitions():
                entries = (work / "serial.log").read_text().splitlines()
                return "101 100 1 0" in entries and "101 101 1 0" in entries

            wait_until(serial_transitions, "IEC 101 did not deliver report and polled events")
            update(a, "x\n")
            client.expect(lambda x: x[0] == 100 and x[2] & 0x80)
            with sqlite3.connect(journal) as db:
                assert db.execute("SELECT COUNT(*) FROM cursors").fetchone()[0] == 1
                assert db.execute("SELECT COUNT(*) FROM events WHERE point=0 AND time_ms=1760000000000").fetchone()[0] >= 2

            a.terminate()
            a.wait(timeout=4)
            client.expect(lambda x: x[0] == 100 and x[2] & 0xC0 == 0xC0)
            client.expect(lambda x: x[0] == 102 and x[1] == 1)
            update(b, "0\n")
            client.expect(lambda x: x[0] == 101 and x[1] == 0 and x[3] == 3)
            a = spawn("a-restart", [FIXTURE, str(a_port)], stdin=subprocess.PIPE)
            client.expect(lambda x: x[0] == 102 and x[1] == 0, timeout=15)

            gateway.kill()
            gateway.wait(timeout=4)
            client.close()
            client = None
            spawn("gateway-restart", args)
            client = wait_until(connect, "IEC 104 unable to connect after restart")
            client.expect(lambda x: x[0] == 100 and x[1] == 1 and x[3] == 3)
        except Exception:
            for path in sorted(work.glob("*.log")):
                print(f"{path.name}:\n{path.read_text()[-2500:]}", file=sys.stderr)
            raise
        finally:
            if client:
                client.close()
            for proc in reversed(processes):
                if proc.poll() is None:
                    proc.terminate()
            for proc in reversed(processes):
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=5)
            stopped.set()
            relay.join(timeout=2)
            for fd in fds:
                os.close(fd)
            for file in files:
                file.close()
    print("MMS site reporting, polling, quality, IEC 101/104, disconnect and durable replay OK")


if __name__ == "__main__":
    main()
