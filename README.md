# Dynamic industrial protocol gateway

A C gateway that builds an IEC 61850 model from SCL engineering files and connects it to Modbus, SPA, IEC 60870-5-101 and IEC 60870-5-104 services. Intended for Linux hosts.

```mermaid
flowchart LR
    SCL[SCL / ICD / CID] --> Parser[Dynamic model loader]
    CSV[Point mappings] --> Model[Shared IEC 61850 model]
    Parser --> Model
    Modbus[Modbus backend] <--> Model
    SPA[SPA serial backend] <--> Model
    Model <--> MMS[MMS clients]
    Model --> GOOSE[GOOSE subscribers]
    Model <--> IEC[IEC 101 / 104 clients]
```

Modbus RTU and SPA require exclusive access to their serial interface. Protocol support does not imply conformance certification or suitability for protection functions.

## Build

Initialize dependencies after cloning:

```sh
git submodule update --init --recursive
make libiec61850-host
make native
```

Install a C compiler, CMake, and development packages for libxml2, Jansson and zlib first. See [build instructions](docs/BUILD_AND_RUN.md) for SDK paths and cross compilation. Run `make help` for available targets.

## Documentation

- [User guide and mapping formats](docs/USER_GUIDE.md)
- [Architecture](docs/ARCHITECTURE.md)
- [Command line reference](docs/RUN_REFERENCE.md)
- [IEC 101/104 integration](docs/IEC60870.md)
- [GOOSE](docs/GOOSE.md) and [SPA](docs/SPA_BRIDGE.md)
- [Validation plan](docs/report_test_plan.md)
- [Release checklist](docs/RELEASING.md)

## Project status

Hardware commissioning and interoperability testing are required before deployment. Tests that use local engineering files are environment-dependent. Site CID files, mapping tables, credentials and generated executables are excluded from version control.

The IEC 61850 dependency is pinned as a Git submodule. IEC 60870 remains a locally modified source snapshot; see the release checklist before changing its provenance or publishing a release.

## Credits and licensing

Author: Kiarash Mebadi. Company: Azarakhsh Maham Shargh.

Dependency licenses remain with their respective projects. A root project license has not yet been selected; redistribution terms must be settled by the copyright owner before a public release.
