"""Check opt-in commands from IEC 101/104 and local MMS against simulated IEDs."""

import csv
import json
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import threading
import time
import os

from test_mms_site import FIXTURE, GATEWAY, ROOT, Master104, free_port, serial_pair, wait_until

LOCAL_OBJECT = "DemoIEDDemo/GGIO1.SPCSO1"


class ControlMaster(Master104):
    def command(self, ioa, state, select, kind=45):
        asdu = bytes([kind, 1, 6, 0, 1, 0]) + ioa.to_bytes(3, "little")
        asdu += bytes([(0x80 if select else 0) | state])
        control = self.sent.to_bytes(2, "little") + self.received.to_bytes(2, "little")
        self.sent += 2
        self.socket.sendall(bytes([0x68, len(control) + len(asdu)]) + control + asdu)

    def confirmation(self, ioa, cause, negative=False, kind=45):
        self.socket.settimeout(4)
        until = time.monotonic() + 8
        while time.monotonic() < until:
            frame = self.frame()
            if frame[0] & 1:
                continue
            self.received = int.from_bytes(frame[:2], "little") + 2
            self.socket.sendall(b"\x68\x04\x01\x00" + self.received.to_bytes(2, "little"))
            asdu = frame[4:]
            if (asdu[0] == kind and int.from_bytes(asdu[6:9], "little") == ioa and
                    asdu[2] & 0x3f == cause):
                assert bool(asdu[2] & 0x40) == negative, asdu.hex()
                return
        raise AssertionError(f"IEC 104 missed cause {cause} for IOA {ioa}")


def main():
    with tempfile.TemporaryDirectory() as work:
        work = Path(work)
        processes = []
        streams = []
        stopped = threading.Event()
        client = None
        serial_a, serial_b, fds, relay = serial_pair(stopped)

        def spawn(name, args, stdin=None):
            stream = (work / f"{name}.log").open("w+")
            streams.append(stream)
            proc = subprocess.Popen(args, stdin=stdin, stdout=stream, stderr=subprocess.STDOUT, text=True)
            processes.append(proc)
            return proc

        try:
            a_port, mms_port, out_port = free_port(), free_port(), free_port()
            fixture = spawn("ied", [FIXTURE, str(a_port), "4"], subprocess.PIPE)
            wait_until(lambda: "READY" in (work / "ied.log").read_text(), "IED not ready")
            config = work / "sources.json"
            diagnostics = work / "health.json"
            config.write_text(json.dumps({
                "diagnostics": str(diagnostics),
                "ieds": [{"alias": "test", "host": "127.0.0.1", "port": a_port,
                          "allow_controls": True, "rcb": "TestLD/LLN0.BR.Events"}],
            }))
            mapping = work / "points.csv"
            with mapping.open("w", newline="") as file:
                writer = csv.writer(file)
                writer.writerow(("iec_status_path", "source", "ied_alias", "remote_fc",
                                 "iec_quality_path", "iec_control_path", "local_control_path",
                                 "common_address", "ioa", "status_type_id", "command_type_id",
                                 "iec101", "iec104", "enabled"))
                writer.writerow(("TestLD/LLN0.State.stVal", "mms", "test", "ST", "TestLD/LLN0.State.q",
                                 "TestLD/LLN0.State", "DemoIED/Demo/GGIO1.SPCSO1.Oper.ctlVal",
                                 1, 100, 1, 45, 1, 1, 1))
                writer.writerow(("TestLD/LLN0.DoubleState.stVal", "mms", "test", "ST",
                                 "TestLD/LLN0.DoubleState.q", "TestLD/LLN0.DoubleState", "",
                                 1, 101, 3, 46, 1, 1, 1))

            args = [GATEWAY, ROOT / "tests/fixtures/demo.icd", str(mms_port),
                    "--ied", "DemoIED", "--ap", "AP1", "--no-goose-model", "--mms-bind", "127.0.0.1",
                    "--mms-sources", config, "--point-map", mapping, "--iec104-bind", "127.0.0.1",
                    "--iec104-port", str(out_port), "--iec101-serial", serial_a,
                    "--iec101-parity", "N", "--iec-command-timeout-ms", "2500"]
            denied = subprocess.run([*args, "--validate"], capture_output=True, text=True, timeout=5)
            assert denied.returncode and "controls not enabled" in denied.stderr
            args.append("--enable-mms-controls")
            validate = subprocess.run([*args, "--validate"], capture_output=True, text=True, timeout=5)
            assert validate.returncode == 0, validate.stderr
            spawn("gateway", args)
            wait_until(lambda: diagnostics.exists() and
                       json.loads(diagnostics.read_text())["ieds"]["test"]["reporting"],
                       "remote IED never started reporting")
            client = ControlMaster(out_port)
            client.expect(lambda x: x[0] == 100 and not x[2])
            client.command(100, 1, False)
            client.confirmation(100, 7, negative=True)
            client.command(100, 1, True)
            client.confirmation(100, 7)
            client.command(100, 1, False)
            client.confirmation(100, 7)
            client.confirmation(100, 10)

            serial = spawn("serial", [FIXTURE, "serial-command", serial_b, "100", "0"])
            assert serial.wait(timeout=12) == 0, "IEC 101 could not operate the IED"
            result = subprocess.run([FIXTURE, "mms", str(mms_port), LOCAL_OBJECT, "1"],
                                    capture_output=True, text=True, timeout=12)
            assert result.returncode == 0, result.stdout + result.stderr
            client.interrogation()
            client.expect(lambda x: x[0] == 100 and x[1] == 1 and x[3] == 20)

            client.command(101, 3, True, kind=46)
            client.confirmation(101, 7, negative=True, kind=46)
            client.command(101, 2, True, kind=46)
            client.confirmation(101, 7, kind=46)
            client.command(101, 2, False, kind=46)
            client.confirmation(101, 7, kind=46)
            client.confirmation(101, 10, kind=46)

            # The IED accepts this operate but never changes its feedback.
            fixture.stdin.write("n\n")
            fixture.stdin.flush()
            time.sleep(0.15)
            client.command(100, 0, True)
            client.confirmation(100, 7)
            client.command(100, 0, False)
            client.confirmation(100, 7)
            client.confirmation(100, 10, negative=True)
            client.interrogation()
            client.expect(lambda x: x[0] == 100 and x[1] == 1 and x[3] == 20)
        except Exception:
            for log in sorted(work.glob("*.log")):
                print(f"{log.name}:\n{log.read_text()[-3500:]}", file=sys.stderr)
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
            for stream in streams:
                stream.close()
    print("IEC 101, IEC 104 and local MMS single/double controls, SBO and readback timeout OK")


if __name__ == "__main__":
    main()
