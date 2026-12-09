# Validate a build

Run `make check` on a Linux host. The tests use a synthetic SCL fixture, temporary CSVs and loopback sockets. They verify independent IEC 101/104 addresses, a nondefault IEC 104 frame profile, supported status encoders, rejection of controls on read-only maps, Modbus TCP reconnection, and the command-to-readback path with a simulator.

The MMS concentrator test uses two loopback IEDs and checks report order, polling fallback, disconnect quality, IEC 101 over linked pseudoterminals, and replay from a journal after restart.

The control tests exercise IEC 101, IEC 104 and local MMS ingress, Modbus RTU/TCP writes, upstream MMS select-before-operate, and negative termination when readback is missing.

For deployment commissioning, test the target image and final engineering files:

1. Run `--validate` with the exact command line or use `dyn-io-run validate` with the target UCI settings.
2. Browse the model with an MMS client. Enable an unbuffered report and check data, quality, timestamps and trigger behavior. For buffered reports, disconnect, change a point, reconnect and check recovery.
3. Check GOOSE APPID, dataset contents and retransmission timing on an isolated Ethernet interface.
4. Verify RS-485 framing, direction turnaround, and IEC 101 balanced or unbalanced behavior with the target adapter.
5. Check every writable binding against controlled test hardware. Verify activation feedback, timeouts, retries and recovery after lost communications.

Record the gateway commit, both submodule revisions, target image and test fixtures with the results.
