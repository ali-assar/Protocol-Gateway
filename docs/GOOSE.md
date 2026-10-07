# GOOSE (IEC 61850-8-1) in dyn-io-server

## What was implemented

1. **ICD/SCL parsing** (`icd_parser.c`)
   - Reads **`<GSEControl>`** under each logical node (`LN` / `LN0`): `name`, `datSet`, `confRev`, `appID` / `appId`, `fixedOffs`, optional `minTime` / `maxTime`.
   - Reads **`Communication` → `SubNetwork` → `ConnectedAP` → `GSE`** for the selected IED / access point and matches **`ldInst`** + **`cbName`** to the GoCB name. **`Address` / `P`** elements fill:
     - `MAC-Address`
     - `APPID` (hex, used as Ethernet APPID in `PhyComAddress`)
     - `VLAN-ID`, `VLAN-PRIORITY`
   - If no **Communication** section matches, defaults are used: multicast MAC `01-0C-CD-01-00-01`, APPID `0x1000` or parsed from **`appID`** on **`<GSEControl>`**.
   - **`appID`** strings up to 127 characters are stored (Siemens paths like `DemoIED/CTRL/LLN0/Control_DataSet_2`).
   - **`MinTime` / `MaxTime`** on **`<GSE>`** under **Communication** are parsed (milliseconds); defaults **4** / **1000** ms if absent (never **-1**).

2. **Dynamic model** (`model_iec.c`)
   - After datasets and reports, **`GSEControlBlock_create`** + **`PhyComAddress_create`** + **`GSEControlBlock_addPhyComAddress`** for each parsed GoCB (same dataset naming rules as reports: LN-local dataset name via **`extract_dataset_name`**).

3. **Runtime** (`model_iec.c` **`start_server`**)
   - **`IedServer_setGooseInterfaceId`** when **`--goose-iface`** is set.
   - **`IedServer_enableGoosePublishing`** after MMS is running **unless** **`--goose-wait-mms`** is passed (then GoCBs stay off until an MMS client sets **GoEna**).

4. **CLI** (`main.c`)
   - **`--goose-iface IFACE`** — OS interface name (Linux: `eth0`, `enp2s0`, …).
   - **`--goose-wait-mms`** — do not auto-enable transmission at startup.

## Requirements

- **libiec61850** built with **`CONFIG_INCLUDE_GOOSE_SUPPORT`** and L2 Ethernet (**`hal_ethernet`**) for your OS.
- Sending GOOSE usually needs **root** or **`CAP_NET_RAW`** on the chosen interface.
- **Dataset** referenced by **`datSet`** must exist on the same LN (typical pattern: datasets + GoCB on **LLN0**).

## How to use

```bash
sudo ./iec61850_csv_server MyIED.cid 102 \
  --ied MyIED --ap S1 \
  --goose-iface eth0
```

- Omit **`--goose-iface`**: GoCBs are still created and visible over MMS, but the stack is not bound to an Ethernet interface for L2 transmission (no wire GOOSE).
- Testing without auto-start:

```bash
sudo ./iec61850_csv_server MyIED.cid 102 --goose-iface eth0 --goose-wait-mms
```

Then enable GoCBs from IEDScout / MMS (**GoEna**).

## ICD checklist

- **`<GSEControl>`** in **LN0** (or other LN) with **`datSet`** pointing at a **`<DataSet>`** on that LN.
- Optional **`Communication`** bindings: **`GSE`** with **`ldInst`**, **`cbName`** = GoCB **`name`**, and **`Address/P`** as above.

## References

- IEC 61850-6 (SCL), IEC 61850-8-1 (GOOSE mapping).
- libiec61850: `IedServer_setGooseInterfaceId`, `IedServer_enableGoosePublishing`, `GSEControlBlock_create`, `PhyComAddress_create`.

