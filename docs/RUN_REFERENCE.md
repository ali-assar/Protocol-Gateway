# dyn-io-server — CLI reference and run combinations

Complete guide for **`iec61850_csv_server`** on Linux.

Build instructions: [BUILD_AND_RUN.md](BUILD_AND_RUN.md)  
GOOSE details: [GOOSE.md](GOOSE.md)  
SPA protocol: [SPA_BRIDGE.md](SPA_BRIDGE.md)

---

## Command syntax

```text
iec61850_csv_server <model.cid> [tcp_port] [options...]
```

| Position | Name | Required | Default |
|----------|------|----------|---------|
| 1 | `model.cid` | Yes | — |
| 2 | `tcp_port` | No | **102** (only if next arg does not start with `-`) |
| … | options | No | see below |

**Examples**

```bash
./iec61850_csv_server DemoIED.cid
./iec61850_csv_server DemoIED.cid 10102
./iec61850_csv_server DemoIED.cid 102 --ied DemoIED --ap P1
```

On PC, prefix with:

```bash
export LD_LIBRARY_PATH=$HOME/libiec61850-sdk/lib
sudo ...   # if port 102 or --goose-iface
```

---

## All switches (options)

### SCL / MMS (IEC 61850 server)

| Switch | Argument | Default | Effect |
|--------|----------|---------|--------|
| `--ied` | `NAME` | first IED in file | Select logical IED (e.g. `DemoIED`) |
| `--ap` | `ACCESSPOINT` | first AP or match | Select access point (e.g. `P1`) |
| `[tcp_port]` | number | `102` | MMS listens on this TCP port |

MMS is **always** started after the model is built from the CID. There is no flag to disable MMS.

### Fieldbus (RS-485) — one protocol at a time

| Switch | Argument | Default | Effect |
|--------|----------|---------|--------|
| `--fieldbus` | `modbus` \| `spa` | `modbus` | Which serial bridge to use |
| `--map` | `file.csv` | — | **Modbus** mapping (only with `modbus`) |
| `--map-spa` | `file.csv` | — | **SPA** mapping (**required** for `spa`) |
| `--serial` | `/dev/ttyUSB0` | off | Enable bridge on this TTY |

**Modbus serial (fixed in code):** 115200 baud, 8 data bits, no parity, 1 stop bit (**8N1**).

**SPA serial (defaults, overridable):**

| Switch | Values | Default |
|--------|--------|---------|
| `--spa-baud` | integer | `9600` |
| `--spa-parity` | `E`, `N`, `O` (one char) | `E` |
| `--spa-data-bits` | `7`, `8` | `7` |
| `--spa-stop-bits` | `1`, `2` | `1` |

→ Default SPA line: **9600 7E1**.

Mapping files in this repo (examples):

| File | Protocol |
|------|----------|
| `DemoIED.csv` | Modbus |
| `DemoIED.csv` | SPA |
| `spa_iec_memory_map_template.csv` | SPA template |

Only rows with **`enabled=1`** in the CSV are polled.

### GOOSE (IEC 61850-8-1, Ethernet L2)

| Switch | Argument | Default | Effect |
|--------|----------|---------|--------|
| `--goose-wait-mms` | (flag) | off | Do **not** set GoEna at startup; enable GoCBs from MMS/IEDScout |
| `--no-goose-model` | (flag) | off | Do not create GoCBs in the model (MMS-only workaround) |

Without `--goose-iface`, GoCBs may still appear in MMS, but **no wire GOOSE**.

### Environment variable

| Variable | Effect |
|----------|--------|
| `DYN_IO_NO_GOOSE_MODEL=1` | Same as `--no-goose-model` |

---

## What is always on vs optional

```text
┌─────────────────────────────────────────────────────────┐
│  ALWAYS (if startup succeeds)                           │
│  • Parse CID → build IedModel → MMS TCP server          │
└─────────────────────────────────────────────────────────┘
         │
         ├─ OPTIONAL: --map + --serial        → Modbus bridge
         ├─ OPTIONAL: --map-spa + --serial    → SPA bridge (needs --fieldbus spa)
         └─ OPTIONAL: --goose-iface            → GOOSE publishing
```

You **cannot** run Modbus and SPA in the **same process** (one `--serial`, one fieldbus).

You **can** run **MMS + Modbus + GOOSE** or **MMS + SPA + GOOSE** together.

---

## Valid and invalid combinations

| Combination | Valid? |
|-------------|--------|
| CID only | Yes — MMS only |
| `--map` without `--serial` | Yes — mapping loaded, no polling |
| `--serial` without `--map` / `--map-spa` | Yes — no fieldbus polling |
| `--map` + `--serial` | Yes — Modbus (default fieldbus) |
| `--map-spa` + `--serial` + `--fieldbus spa` | Yes — SPA |
| `--goose-iface` + anything above | Yes |
| `--map` + `--map-spa` | **No** — rejected |
| `--fieldbus modbus` + `--map-spa` | **No** |
| `--fieldbus spa` + `--map` | **No** |
| `--fieldbus spa` without `--map-spa` | **No** |
| `--spa-baud` with `--fieldbus modbus` | Ignored (harmless) |

**Implicit Modbus:** `--map` and `--serial` imply Modbus even if `--fieldbus modbus` is omitted.

---

## Run matrix (E01 BCU examples)

Replace paths/interface for your machine.

### PC (native)

| # | Mode | One-line command |
|---|------|------------------|
| 1 | MMS only | `LD_LIBRARY_PATH=$HOME/libiec61850-sdk/lib ./iec61850_csv_server /path/to/local/CID/DemoIED.cid 10102 --ied DemoIED --ap P1` |
| 2 | MMS + Modbus | `LD_LIBRARY_PATH=$HOME/libiec61850-sdk/lib ./iec61850_csv_server /path/to/local/CID/DemoIED.cid 10102 --ied DemoIED --ap P1 --map DemoIED.csv` |
| 3 | MMS + Modbus + serial | `LD_LIBRARY_PATH=$HOME/libiec61850-sdk/lib ./iec61850_csv_server /path/to/local/CID/DemoIED.cid 10102 --ied DemoIED --ap P1 --map DemoIED.csv --serial /dev/ttyUSB0` |
| 4 | MMS + GOOSE | `sudo LD_LIBRARY_PATH=$HOME/libiec61850-sdk/lib ./iec61850_csv_server /path/to/local/CID/DemoIED.cid 102 --ied DemoIED --ap P1 --goose-iface enp0s3` |
| 5 | MMS + Modbus + GOOSE | `sudo LD_LIBRARY_PATH=$HOME/libiec61850-sdk/lib ./iec61850_csv_server /path/to/local/CID/DemoIED.cid 102 --ied DemoIED --ap P1 --map DemoIED.csv --goose-iface enp0s3` |
| 6 | MMS + SPA + GOOSE | `sudo LD_LIBRARY_PATH=$HOME/libiec61850-sdk/lib ./iec61850_csv_server /path/to/local/CID/DemoIED.cid 102 --ied DemoIED --ap P1 --fieldbus spa --map-spa DemoIED.csv --serial /dev/ttyUSB0 --goose-iface enp0s3` |


---

## Startup order (what the program does)

1. Parse CLI  
2. `icd_set_active_ied` (if `--ied`)  
3. Load and parse CID (`icd_load`)  
4. Build IedModel from SCL (`build_model_from_icd`)
5. Load mapping CSV (if `--map` or `--map-spa`)  
6. Resolve bindings to `DataAttribute`s  
8. `start_server` — MMS listen, optional GOOSE enable, start Modbus or SPA thread  

Success line:

```text
✅ MMS server listening on TCP 102 ...
```

---

## Exit codes

| Code | Meaning |
|------|---------|
| 0 | Server ran and shut down cleanly |
| 1 | Usage error, unknown argument, or fieldbus/CLI conflict |
| 3 | CID load failed |
| 4 | Model build failed |
| 5 | Mapping CSV load failed |
| 6 | Mapping resolve failed (path not in model) |
| other | `start_server` failure (e.g. cannot bind port 102) |

---

## IEDScout / MMS client

| Setting | Typical value |
|---------|----------------|
| Host | Router `192.0.2.10` or PC IP / `127.0.0.1` |
| Port | `102` or `10102` |
| IED name | Same as `--ied` (e.g. `DemoIED`) |

Only **one** server instance per IP on port 102.

---

## Mapping CSV formats (short)

### Modbus (`--map`)

```text
iec_path,fc,cdc,modbus_type,modbus_address,modbus_device_id,enabled,description
```

### SPA (`--map-spa`)

```text
iec_path,fc,cdc,spa_slave_id,spa_channel,spa_category,spa_data_number,spa_cmd_open,spa_cmd_close,enabled,description
```

`iec_path` format: `IED_NAME/LD/LN.DO.da` (slashes), e.g. `DemoIED/CTRL/ARGAPC1.SPCSO.Oper.ctlVal`.

---

## Choosing a combination (quick guide)

| Goal | Minimum command flags |
|------|------------------------|
| Test CID / IEDScout only | `cid --ied … --ap …` |
| Modbus gateway | `--map … --serial …` |
| SPA gateway | `--fieldbus spa --map-spa … --serial …` |
| Publish GOOSE | add `--goose-iface IFACE` |
| Lab without GoCB in model | add `--no-goose-model` |
| Control GoEna from IEDScout | add `--goose-wait-mms` |

---

## Related files

| Document | Topic |
|----------|--------|
| [BUILD_AND_RUN.md](BUILD_AND_RUN.md) | Compile natively |
| [GOOSE.md](GOOSE.md) | GoCB, MAC/APPID, testing |
| [SPA_BRIDGE.md](SPA_BRIDGE.md) | SPA wire format, manuals |
| [../README.md](../README.md) | Project overview |
