# Build and run on Linux

Guide for **dyn-io-server** (`iec61850_csv_server` on Linux).

Project root (adjust if your clone path differs):

```text
/path/to/local/repos/dyn-io-server
```

---

## Prerequisites

### Ubuntu / Debian (native PC build)

```bash
sudo apt update
sudo apt install -y build-essential cmake pkg-config \
  libxml2-dev libjansson-dev zlib1g-dev
```

## Environment variables (copy-paste)

Add these in the shell where you build, or put them in `~/.bashrc` / a small `env.sh` you `source` before building.

### Native (host) — optional

```bash
export IECSDK="$HOME/libiec61850-sdk"
export LD_LIBRARY_PATH="$IECSDK/lib:${LD_LIBRARY_PATH:-}"
```

## Native build (PC, x86_64)

Binary: **`iec61850_csv_server`**

### 1. One-time: host libiec61850

From the project root:

```bash
cd /path/to/local/repos/dyn-io-server
make libiec61850-host
```

Installs to **`$HOME/libiec61850-sdk`** (`include/`, `lib/libiec61850.so`).

**CMake cache error after moving the repo** (paths like `protocol convertor/project/...`):

```bash
rm -rf third_party/libiec61850/build-host
make libiec61850-host
```

### 2. Build the server

```bash
cd /path/to/local/repos/dyn-io-server
make clean
make
# or: make IECSDK=$HOME/libiec61850-sdk
```

### 3. Run on the PC

Runtime needs the host library:

```bash
cd /path/to/local/repos/dyn-io-server
export LD_LIBRARY_PATH=$HOME/libiec61850-sdk/lib

# MMS only — high port (no root)
./iec61850_csv_server /path/to/local/CID/DemoIED.cid 10102 \
  --ied DemoIED --ap P1

# With Modbus mapping CSV
./iec61850_csv_server /path/to/local/CID/DemoIED.cid 10102 \
  --ied DemoIED --ap P1 \
  --map DemoIED.csv

# Standard MMS port 102 (root)
sudo LD_LIBRARY_PATH=$HOME/libiec61850-sdk/lib ./iec61850_csv_server \
  /path/to/local/CID/DemoIED.cid 102 \
  --ied DemoIED --ap P1 \
  --map DemoIED.csv
```

**GOOSE on PC** — use your PC interface (`ip -br link`), often needs root:

```bash
sudo LD_LIBRARY_PATH=$HOME/libiec61850-sdk/lib ./iec61850_csv_server \
  /path/to/local/CID/DemoIED.cid 102 \
  --ied DemoIED --ap P1 \
  --map DemoIED.csv \
  --goose-iface enp0s3
```

Replace `enp0s3` with `wlan0`, `wlp2s0`, etc.

**Notes**

- Connect MMS clients to `127.0.0.1` and the port you chose (`10102` or `102`).

---

## Quick reference

| Target | Command | Output |
|--------|---------|--------|
| Host libiec61850 | `make libiec61850-host` | `~/libiec61850-sdk` |
| Native server | `make` | `iec61850_csv_server` |
| Clean | `make clean` | removes both binaries |

---

## Troubleshooting

| Problem | Fix |
|---------|-----|
| `libxml/parser.h: No such file` (native) | `sudo apt install libxml2-dev` |
| `cannot find -liec61850` (native) | `make libiec61850-host` then `make` |
| `libiec61850.so.1.6.1: cannot open shared object file` (run) | `export LD_LIBRARY_PATH=$HOME/libiec61850-sdk/lib` |
| CMake cache / wrong source directory | `rm -rf third_party/libiec61850/build-host` then `make libiec61850-host` |
| Segfault right after `loading SCL` (old build) | Deploy binary with GOOSE `confRev` double-free fix in `icd_parser.c` |
| Crash / hang at `building logical nodes` (old build) | Deploy binary with `LinkedList_destroyStatic` fix in `model_iec.c` |

---

## Related docs

- [GOOSE.md](GOOSE.md) — GOOSE options and SCL addressing
- [SPA_BRIDGE.md](SPA_BRIDGE.md) — SPA fieldbus
- [../README.md](../README.md) — project overview
