# Protocol Gateway

Build an IEC 61850 model from an SCL file and connect it to Modbus RTU or Modbus TCP. The gateway serves the shared model over MMS, can publish GOOSE, and can expose mapped points to IEC 60870-5-101 and IEC 60870-5-104 clients. The site concentrator also collects read-only telemetry from remote IEC 61850 IEDs.

```mermaid
flowchart LR
    SCL["SCL model"] --> Gateway["Gateway and live IEC 61850 model"]
    CSV["Point map"] --> Gateway
    Source["Selected fieldbus"] <--> Gateway
    Gateway <--> MMS["MMS clients"]
    Gateway --> GOOSE["GOOSE subscribers"]
    Gateway <--> IEC["IEC 101 / 104 clients"]
```

The gateway builds natively on Linux. Serial links use USB adapters or serial drivers that handle RS-485 direction.

## Quick start

On Debian or Ubuntu, install the build prerequisites and run the test suite:

```sh
sudo apt install build-essential cmake git pkg-config libxml2-dev libjansson-dev libsqlite3-dev zlib1g-dev python3
git submodule update --init --recursive
make -j4 check
```

Validate the synthetic example without opening sockets or serial devices:

```sh
./iec61850_csv_server tests/fixtures/demo.icd 15000 \
  --ied DemoIED --ap AP1 --point-map docs/examples/demo-points.csv \
  --iec104-port 2404 --validate
```

Remove `--validate` and add `--mms-bind 127.0.0.1 --iec104-bind 127.0.0.1` for a local read-only demo. The example uses simulated model values and needs no relay.

## Documentation

- [Build and deploy](docs/BUILD_AND_RUN.md) on Linux.
- [Configure and run the gateway](docs/USER_GUIDE.md), including point maps and transports.
- [IEC 101/104 interoperability](docs/IEC60870.md), including supported types and command feedback.
- [IEC 61850 site concentrator](docs/CONCENTRATOR.md) for MMS collection and IEC 101/104 forwarding.
- [Mapped protocol controls](docs/CONTROLS.md) for IEC 101/104 and MMS command routing.
- [Architecture](docs/ARCHITECTURE.md) and [validation](docs/VALIDATION.md).
- [Release checklist](docs/RELEASING.md).

## Credits and licensing

The gateway was authored by Kiarash Mebadi at Azarakhsh Maham Shargh. Each pinned dependency includes its own license. The gateway's root license is pending confirmation by the copyright owner. See the [licensing options](docs/LICENSING.md).
