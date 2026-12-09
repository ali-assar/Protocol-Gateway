# IEC 61850 site concentrator

Protocol Gateway can collect MMS telemetry from configured IEDs and publish mapped points through IEC 60870-5-101 and IEC 60870-5-104. Run it without a local MMS server, or add MMS inputs to an existing gateway that serves a local SCL model and Modbus.

```mermaid
flowchart LR
    A["IED report control block"] --> B["Per-IED MMS session"]
    C["IED attribute reads"] --> B
    B --> D["Current values and quality"]
    B --> J["Ordered event journal"]
    D --> G["General interrogation and point reads"]
    J --> E["IEC 101 / 104 spontaneous events"]
    G --> S["SCADA"]
    E --> S
```

## Configure and validate

The [site JSON](examples/mms-site.json) identifies devices by a unique alias. Set `host`, optional `port` (102), `poll_ms` (1000), and `timeout_ms` (1500) per device. Set `rcb` to an existing buffered or unbuffered report control block dedicated to this client. The gateway enables that block and requests general interrogation. It uses existing datasets and falls back to reads for unmapped report members or when reporting cannot be enabled. It supports up to 32 configured IEDs.

Use the [point map](examples/mms-site-points.csv) to define stable SCADA addresses. Set `source=mms`, `ied_alias`, and `remote_fc` (`ST` or `MX`). Use the remote MMS attribute reference in `iec_status_path`, such as `FeederAProtection/XCBR1.Pos.stVal`. Optional quality and timestamp references use the same functional constraint as the value. Report dataset entries must reference the individual mapped attributes and their configured quality and time attributes. Structured members and quality or time references outside the dataset use polling instead.

Use a supported IEC process value type with quality. An `@comm_lost` point is a single-point communications alarm for its alias. An absent source time uses the gateway's receive time. A configured timestamp read failure marks quality invalid. Disconnects retain the last value and mark it invalid and non-topical. A new source with no sample appears invalid. Communications status is independent per device.

```sh
./iec61850_csv_server --concentrator \
  --mms-sources docs/examples/mms-site.json \
  --point-map docs/examples/mms-site-points.csv \
  --iec104-bind 127.0.0.1 --iec104-port 2404 --validate
```

Validation checks local files without contacting an IED, opening an IEC listener, or creating the event journal. The examples use reserved documentation addresses. Replace them with approved IED endpoints before starting. Remove `--validate` to run, and add `--iec101-serial /dev/ttyUSB0` for serial delivery. Headless mode never starts a downstream MMS server. For mixed sources, replace `--concentrator` with a local model and MMS port, and use the unified point map for local, Modbus, and MMS rows. IEC 104 uses single redundancy-group mode when MMS sources are configured.

## Draft a site from SCD

```sh
python3 tools/scd_inventory.py site.scd build/inventory
```

The importer lists IED access points with IP addresses and explicit ST/MX dataset attributes. It writes JSON and CSV drafts without contacting devices. The CSV rows start disabled with blank IEC addresses and type IDs. Review the network, data references, types, addresses, report ownership and device-specific SCADA profile before enabling each row. Stations with multiple IP addresses for one access point need an unambiguous network selection in the input file.

If the live model differs from its engineering file, browse the configured IEDs to draft candidate ST/MX attributes directly. Browsing does not enable reporting or populate SCADA addresses. A browse that reports incomplete results exits with an error so the draft can be reviewed.

```sh
./iec61850_csv_server --mms-inventory site.json > build/live-points.draft.csv
```

## Events, recovery, and diagnostics

A report contributes each changed mapped sample in order, even when two transitions arrive between local model scans. Polling still sees only values present at read time. IEC 101 and 104 have independent journal delivery cursors. A full transport queue applies backpressure to its output.

Set `journal` to enable file-backed SQLite storage. Create the parent directory and allow only the gateway user to write there. The gateway commits each report segment's events and saves a buffered report entry ID only after the final segment. When the IED accepts the saved ID, it resumes there and refreshes the current state via general interrogation. Sequence gaps, changes to the report configuration and IED buffer overflow trigger resynchronization. If the gateway queue reaches 16,384 pending events, it records a gap and attempts resynchronization when space is available. Gap recovery can recover current values but cannot reconstruct events the IED already discarded.

The journal retains pending events and a bounded tail of up to 16,384 events handed to the IEC libraries. On restart it replays both. A library handoff is not an end-to-end acknowledgment, so SCADA may see duplicates. Keep the same configuration and point map with a journal. Archive the old journal and use a new file when mappings or IED settings change. Without `journal`, the queue and buffered report cursors live only in memory.

Set `diagnostics` to a separate writable file path. The gateway updates it atomically with per-IED connection status, reporting mode, last report time, stale count, gaps, dropped events and global queue depth. Check these counters after reconnect or a journal error.

Use a trusted control network and assign report blocks that no other client uses. Remote rows accept only telemetry by default. See [Mapped protocol controls](CONTROLS.md) to explicitly enable a writable MMS binding. Test report ownership, buffering, point quality, timestamps and serial turnaround on the actual devices before commissioning.
