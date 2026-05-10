# aSIM IEC 61850 Dynamic Server

## Overview
This project builds a **dynamic IEC 61850 server** based on an SCL/ICD file. The
primary goal is to ingest an ICD description, construct the logical device /
logical node hierarchy at runtime, and expose an MMS server that behaves like
the original device. The code is written in C and uses the
[`libiec61850`](https://www.mz-automation.de) SDK.

## Key Features
- 📦 **ICD-driven model creation** (`icd_parser.c`, `model_iec.c`) – logical
  devices, logical nodes, data objects, data attributes, datasets, and report
  control blocks are created dynamically from the SCL file.
- 🧾 **Report Control Blocks** – buffered and unbuffered RCBs are parsed and
  created so that tools such as IEDScout can subscribe to dataset reports.
- 🔁 **Runtime MMS server** (`start_server`) – exposes the generated model over
  the standard 61850 MMS interface. Multiple ICDs can be loaded by selecting
  `--ied` and `--ap` on the command line.
- 🔌 **Online Modbus bridge** (`mapping.c`, `modbus_bridge.c`) – CSV mapping
  files are parsed and bound to live IEC 61850 data attribute handles. A
  background thread polls Modbus RTU (coils, discrete inputs, input registers)
  over RS-485 and pushes the values into the MMS server in real time. Contiguous
  addresses are read in batches to reduce Modbus traffic.
- 🧪 **Test plan** (`docs/report_test_plan.md`) – step-by-step instructions for
  enabling datasets, activating reports, and validating triggers using the SDK
  sample client or IEDScout.

## Project Structure
```
├── main.c                 # CLI entry point, builds model & starts server
├── model_iec.c/.h         # Dynamic model builder and MMS server wrapper
├── icd_parser.c/.h        # XML parser for ICD/SCL (libxml2 based)
├── mapping.c/.h           # CSV mapping loader for IEC→Modbus links
├── docs/report_test_plan.md
└── README.md              # You are here
```

## Building
```bash
make
```
Prerequisites:
- `libiec61850` SDK (headers + libraries)
- `libxml2`, `jansson`, `pthread`

Edit the `Makefile` if your SDK paths differ.

## Running a Server
```bash
./iec61850_csv_server <ICD file> [tcp_port] \
    [--ied NAME] [--ap ACCESSPOINT] \
    [--map mapping.csv] [--serial /dev/ttyS2]

# Example
./iec61850_csv_server DemoIED.cid 15000 \
    --ied DemoIED --ap S1 \
    --map DemoIED.csv \
    --serial /dev/ttyS2
```
The optional `--ied` / `--ap` filters limit parsing to one device inside a
larger SCL file. Supplying `--map` loads the Modbus CSV, resolves each entry
against the dynamic IEC model, and enables polling. The `--serial` option starts
the Modbus bridge on the given RS-485 port (non-blocking, 115200-8-N-1).

Polling cadence defaults to 1000 ms; adjust `MODBUS_POLL_INTERVAL_MS` in
`modbus_bridge.c` to tune it for your deployment.

### CSV Expectations
- Columns: `iec_path,fc,cdc,modbus_type,modbus_address,modbus_device_id,enabled,description`
- Supported `modbus_type`: `coil`, `discrete_input`, `input_register`, `holding_register`
- Use `.bitN` suffixes to map individual bits of SPC/DPC values to coils or
  discrete inputs (e.g. `Pos.stVal.bit0`, `Pos.stVal.bit1`).
- `FLOAT32`/`FLOAT64` IEC attributes (e.g. `mag.f`) are currently updated by casting the polled Modbus register value to float/double (single-register numeric source).

## Testing Reports
Follow `docs/report_test_plan.md` for a detailed walkthrough. In short:
1. Start the server (choose a port >=102 if running as non-root).
2. Use the SDK sample client or IEDScout to enable the desired RCB
   (e.g. `brcbRelayDin`).
3. Modify the dataset members (either programmatically or via IEDScout) and
   observe generated reports.

## Modbus Bridge Roadmap
- ✅ CSV rows are resolved to live MMS attributes; Modbus coils/inputs/registers
  are polled cyclically and update the IEC 61850 cache (triggering reports).
- ✅ Contiguous Modbus addresses are batched into range reads during polling.
- ⏭️ Planned next steps:
  - add write-back for control operations (FC=CO) to Modbus coils/registers;
  - support multi-register analog values (INT32, FLOAT32) with scaling;
  - expose configurable polling intervals and diagnostics (per-point status).

## Credits
- Author: **Kiarash Mebadi** <kiyarash.mebadi@gmail.com>
- Company: **Azarakhsh Maham Shargh**
