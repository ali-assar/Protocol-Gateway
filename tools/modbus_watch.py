#!/usr/bin/env python3
"""Watch a bounded Modbus TCP read range and print value changes.

Only function codes 1, 2, 3, and 4 are sent. CSV addresses are one-based;
Modbus PDU addresses are zero-based.
"""

import argparse
import socket
import struct
import sys
import time


TABLES = {
    "coil": (1, "bit"),
    "discrete_input": (2, "bit"),
    "holding_register": (3, "word"),
    "input_register": (4, "word"),
}


def receive_exact(sock, count):
    data = bytearray()
    while len(data) < count:
        part = sock.recv(count - len(data))
        if not part:
            raise ConnectionError("Modbus TCP connection closed")
        data.extend(part)
    return bytes(data)


def read_range(host, port, unit, function, start, count, timeout, transaction):
    pdu = struct.pack(">BHH", function, start - 1, count)
    packet = struct.pack(">HHHB", transaction, 0, len(pdu) + 1, unit) + pdu
    with socket.create_connection((host, port), timeout=timeout) as sock:
        sock.settimeout(timeout)
        sock.sendall(packet)
        header = receive_exact(sock, 7)
        tid, protocol, length, returned_unit = struct.unpack(">HHHB", header)
        if tid != transaction or protocol != 0 or returned_unit != unit or not 3 <= length <= 254:
            raise ValueError("Invalid Modbus TCP response header")
        body = receive_exact(sock, length - 1)
    if len(body) == 2 and body[0] == function | 0x80:
        raise ValueError(f"Modbus exception {body[1]} for function {function}")
    if len(body) < 2 or body[0] != function or body[1] != len(body) - 2:
        raise ValueError("Invalid Modbus response payload")
    values = body[2:]
    if function in (1, 2):
        if len(values) != (count + 7) // 8:
            raise ValueError("Wrong bit count in response")
        return [(values[i // 8] >> (i % 8)) & 1 for i in range(count)]
    if len(values) != count * 2:
        raise ValueError("Wrong register count in response")
    return list(struct.unpack(">" + "H" * count, values))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("host", help="relay or Modbus TCP gateway IP")
    parser.add_argument("--port", type=int, default=502)
    parser.add_argument("--unit", type=int, default=1, help="Modbus unit ID (default: 1)")
    parser.add_argument("--table", choices=TABLES, required=True)
    parser.add_argument("--start", type=int, required=True,
                        help="first one-based CSV address to read")
    parser.add_argument("--count", type=int, default=16, help="points to read (default: 16)")
    parser.add_argument("--individual", action="store_true",
                        help="read each address separately when the device rejects a range")
    parser.add_argument("--samples", type=int, default=30, help="read cycles (default: 30)")
    parser.add_argument("--interval", type=float, default=1.0, help="seconds between cycles")
    parser.add_argument("--timeout", type=float, default=2.0, help="TCP timeout in seconds")
    args = parser.parse_args()
    function, kind = TABLES[args.table]
    limit = 2000 if kind == "bit" else 125
    if not 1 <= args.port <= 65535 or not 0 <= args.unit <= 247:
        parser.error("port or unit ID out of range")
    if not 1 <= args.start <= 65536 or not 1 <= args.count <= limit or args.start + args.count > 65537:
        parser.error(f"start/count out of range (maximum {limit} points per read)")
    if args.samples < 2 or args.interval < 0.2 or args.timeout <= 0:
        parser.error("samples must be >= 2; interval >= 0.2 s; timeout > 0")

    print(f"Read-only watch: {args.host}:{args.port}, unit {args.unit}, "
          f"{args.table}, CSV addresses {args.start}..{args.start + args.count - 1}", flush=True)
    previous = None
    successful_reads = 0
    for sample in range(args.samples):
        try:
            if args.individual:
                values = []
                for offset in range(args.count):
                    try:
                        result = read_range(args.host, args.port, args.unit, function,
                                            args.start + offset, 1, args.timeout,
                                            1 + (sample * args.count + offset) % 65535)
                        values.append(result[0])
                    except (OSError, ValueError) as exc:
                        if sample == 0:
                            print(f"Unavailable {args.table} CSV address {args.start + offset}: {exc}",
                                  flush=True)
                        values.append(None)
            else:
                values = read_range(args.host, args.port, args.unit, function,
                                    args.start, args.count, args.timeout, sample + 1)
        except (OSError, ValueError) as exc:
            print(f"Sample {sample + 1}: {exc}", flush=True)
            previous = None
        else:
            if any(value is not None for value in values):
                successful_reads += 1
            if previous is None:
                print("Baseline: " + ", ".join(f"{args.start + i}={value}"
                                              for i, value in enumerate(values) if value is not None), flush=True)
            else:
                for i, (old, new) in enumerate(zip(previous, values)):
                    if old is not None and new is not None and old != new:
                        print(f"CHANGED {args.table} CSV address {args.start + i}: "
                              f"{old} -> {new}", flush=True)
            previous = values
        if sample + 1 < args.samples:
            time.sleep(args.interval)
    if not successful_reads:
        print("No successful Modbus reads. Check the unit ID, table, and address range.",
              file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
