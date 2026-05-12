# aSIM IEC 61850 Dynamic Server

## Overview

This project builds a **dynamic IEC 61850 MMS server** from an SCL / ICD file: logical devices, logical nodes, data attributes, datasets, report control blocks, and **GOOSE control blocks (GoCB)** are instantiated when present in the CID/ICD. Field-bus bridges optionally attach to **one** RS-485 serial backend at a time—either **Modbus RTU** (`modbus_bridge.c`) or **ABB-style SPA ASCII** (`spa_bridge.c`, `spa_protocol.c`)—and push or pull mapped `DataAttribute` values as in the ICD. Modbus and SPA cannot share the same serial port concurrently; select the backend with `--fieldbus`.

## What was added (SPA / fieldbus selection)

- **SPA protocol layer in C** (`spa_protocol.c`, `spa_protocol.h`): framing aligned with the *spa-gl* Go reference (literal `:XX` on many lines; XOR checksum helper for time-sync style packets).
- **`--fieldbus modbus|spa`**: default `modbus`; SPA mode requires **`--map-spa`** (not `--map`).
- **`spa_bridge.c`**: pthread worker, SPA-specific `termios` (defaults **9600 7E1**), periodic reads for mapped points and optional **CO** writes using `spa_cmd_open` / `spa_cmd_close`.
- **SPA IEC memory map CSV** parsed by `load_spa_mapping_csv()` in `mapping.c`; template file **`spa_iec_memory_map_template.csv`** for operators.
- **ABB documentation**: semantics (channels, categories, data numbers) come from the **relay / protocol manual**, e.g. **1MRK 511 306-UEN** and **1MRK 511 396-UEN** (*670 Series 2.0 IEC SPA Communication Protocol Manual*). Channel tables are device-specific—not defined by this gateway.
- Short architecture notes: **`docs/SPA_BRIDGE.md`**.
- **GOOSE (IEC 61850-8-1)** — **`GSEControl`** + optional **`Communication`/`GSE`** addressing parsed from SCL; **`--goose-iface`** selects the Ethernet NIC for transmission. Details: **`docs/GOOSE.md`**.

## Project structure

```
├── main.c                   # CLI: ICD load, mapping load, start MMS server
├── model_iec.c/.h           # Dynamic model + `start_server`
├── icd_parser.c/.h          # SCL / ICD XML (libxml2)
├── mapping.c/.h             # Modbus CSV + SPA CSV → unified `MapRow`
├── modbus_bridge.c/.h       # Modbus RTU thread
├── spa_protocol.c/.h        # SPA ASCII helpers
├── spa_bridge.c/.h            # SPA serial thread + control hooks
├── spa_iec_memory_map_template.csv
├── docs/report_test_plan.md
├── docs/SPA_BRIDGE.md
├── docs/GOOSE.md
└── README.md
```

## Building

Run from this directory (or `make -C /path/to/dyn-io-server`):

```bash
make              # same as `make native` — host **gcc**, binary `iec61850_csv_server`
make help         # targets and IECSDK hints
```

If the linker reports **`cannot find -liec61850`**, install a **host** (x86_64) build of the library — the bundled tree under **`third_party/libiec61850`** is the upstream CMake project:

```bash
make libiec61850-host    # cmake Release build, install to ~/libiec61850-sdk
make
```

Requires **`cmake`**. Override install prefix: **`make libiec61850-host IECSDK_INSTALL_HOST=/usr/local`** (then **`make IECSDK=/usr/local`**).

Prerequisites:

- **`libiec61850`** (headers + libs): **`IECSDK`** defaults to `$(HOME)/libiec61850-sdk`. You still need a **host** **`libiec61850.so`** (or `.a`): install/build one under **`IECSDK/lib`**, or rely on **`/usr/local/lib`** / **`/usr/lib/x86_64-linux-gnu`** (Makefile adds those `-L` paths when the SDK lib dir has no library). Override with **`make IECSDK=/prefix`**.
- **`libxml2`**, **`jansson`**, **`pthread`**, **`zlib`**.

**Native Ubuntu test build** always uses **`CC_NATIVE`** (default **`gcc`**).




## Running

### Modbus (default)

```bash
./iec61850_csv_server <ICD file> [tcp_port] \
    --fieldbus modbus \
    [--ied NAME] [--ap ACCESSPOINT] \
    [--map mapping.csv] \
    [--serial /dev/ttyUSB0]

./iec61850_csv_server DemoIED.cid 15000 \
    --ied DemoIED --ap S1 \
    --map DemoIED.csv \
    --serial /dev/ttyUSB0
```

Modbus serial defaults: **115200 8N1** (see `main.c` / `modbus_bridge.c`).

### SPA

```bash
./iec61850_csv_server <ICD file> [tcp_port] \
    --fieldbus spa \
    [--ied NAME] [--ap ACCESSPOINT] \
    --map-spa spa_mapping.csv \
    [--serial /dev/ttyUSB0] \
    [--spa-baud 9600] [--spa-parity E] [--spa-data-bits 7] [--spa-stop-bits 1]
```

SPA serial defaults: **9600 baud, 7 data bits, even parity, 1 stop bit** (`7E1`). Override with **`--spa-baud`**, **`--spa-parity`** (`E`/`N`/`O`), **`--spa-data-bits`**, **`--spa-stop-bits`**.

### CLI flags (reference)

| Flag | Meaning |
|------|---------|
| `<model.cid>` | Required ICD/CID path |
| `[tcp_port]` | MMS TCP port (default **102**; use **≥102** when not root) |
| `--ied`, `--ap` | Select IED / access point inside a multi-IED SCL file |
| `--fieldbus modbus\|spa` | Active serial protocol (default **modbus**) |
| `--map` | Modbus mapping CSV (`--fieldbus modbus`) |
| `--map-spa` | SPA mapping CSV (**required** for `--fieldbus spa`) |
| `--serial` | Serial device path; enables the selected bridge |
| `--spa-baud`, `--spa-parity`, `--spa-data-bits`, `--spa-stop-bits` | SPA line parameters only |
| **`--goose-iface`** *IFACE* | Bind L2 GOOSE TX/RX to this Ethernet interface (Linux name, e.g. **eth0**) |
| **`--goose-wait-mms`** | Do not set **GoEna** at startup; MMS client enables GoCBs |

Conflicting combinations are rejected (e.g. **`--map`** together with **`--map-spa`**, or **`--fieldbus spa`** with **`--map`**).

### GOOSE

When your CID defines **`<GSEControl>`** datasets and optional **Communication** section **GSE** MAC/APPID/VLAN, run with root/capabilities:

```bash
sudo ./iec61850_csv_server model.cid 102 --ied IED1 --ap S1 --goose-iface eth0
```

See **`docs/GOOSE.md`** for ICD fields and behaviour.

Polling intervals are defined in `modbus_bridge.c` (`MODBUS_POLL_INTERVAL_MS`) and `spa_bridge.c` (`SPA_POLL_INTERVAL_MS`).

## Mapping files

### Modbus CSV

Columns:

`iec_path,fc,cdc,modbus_type,modbus_address,modbus_device_id,enabled,description`

- **`modbus_type`**: `COIL`, `DISCRETE_INPUT`, `INPUT_REGISTER`, `HOLDING_REGISTER`
- Use **`.bitN`** on `iec_path` for per-bit SPC/DPC mapping where applicable.

### SPA CSV

Columns:

`iec_path,fc,cdc,spa_slave_id,spa_channel,spa_category,spa_data_number,spa_cmd_open,spa_cmd_close,enabled,description`

- **`spa_slave_id`**: 1–254
- **`spa_channel`**, **`spa_category`**, **`spa_data_number`**: strings as used on the wire (e.g. channel `120`, category `V`, data number `1`)
- **`spa_cmd_open` / `spa_cmd_close`**: optional command-type digits for **`FC=CO`** rows (`>idW…` template)
- Lines starting with **`#`** are treated as comments (ignored by `load_spa_mapping_csv`)

Start from **`spa_iec_memory_map_template.csv`**. Interpret channel/category/data numbers using the **relay manual** / SPA protocol PDF—not this repository.

## Troubleshooting

- **Only one bridge** may use the serial port; pick **`--fieldbus`** accordingly.
- **`Permission denied` on `/dev/tty*`**: add user to `dialout` or adjust device permissions.
- **MMS port 102** typically requires root; use e.g. **15000** for unprivileged tests.
- **GOOSE** on Linux usually needs **sudo** or **`CAP_NET_RAW`** on **`--goose-iface`**.
- Reports / RCB validation: **`docs/report_test_plan.md`**.

## Test plan

See **`docs/report_test_plan.md`** for buffered/unbuffered reports and client checks.

## Credits

- Author: **Kiarash Mebadi** <kiyarash.mebadi@gmail.com>
- Company: **Azarakhsh Maham Shargh**
