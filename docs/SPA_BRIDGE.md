# SPA fieldbus bridge

## Role

`spa_protocol.c` implements ABB-style SPA ASCII transport: request lines `>idR...` / `>idW...` with `\r\n` framing, and parses responses of the form `<idA:...` (positive) or `<idN` (negative). `spa_bridge.c` runs a single polling thread on the configured serial port, issues read requests for each enabled SPA mapping row, and updates bound IEC 61850 `DataAttribute` values in the live MMS server (same end goal as `modbus_bridge.c`).

## Relation to `spa-gl` (Go)

The separate Go reference stack (*spa-gl*) uses the same on-wire patterns (including literal `:XX` on many `R`/`W` lines). This C port does **not** use NATS: poll results and control operations update the `libiec61850` model directly.

## Parity and scope

- **Shipped now:** cyclical **read** polling for `ST` / `MX` (and other non-`CO`) rows, plus **control** for `FC=CO` using `spa_cmd_open` / `spa_cmd_close` in the write template.
- **Not yet:** full multi-relay state machine, event list polling (`RL`), or time sync to SPA address 900. Those can be added on top of `spa_transact` if required.

## Files

| File            | Purpose                                      |
|----------------|----------------------------------------------|
| `spa_protocol.c` | Line format, checksum helper, response parse |
| `spa_bridge.c`   | `termios`, RS-485 direction, pthread loop    |
| `mapping.c`      | `load_spa_mapping_csv` → `MapRow` (SPA)      |

## Semantics

The C code does **not** define what “channel 120 / I / 1” means for your installation. That mapping is **device-specific** and must be taken from the official relay documentation (data catalogue), not from this gateway.

Document references often cited for 670 / Relion SPA: **1MRK 511 306-UEN**, **1MRK 511 396-UEN** (*670 Series 2.0 IEC SPA Communication Protocol Manual*).
