# Architecture

| Directory | Responsibility |
| --- | --- |
| [`src/app`](../src/app) | Command line, validation, and server startup |
| [`src/config`](../src/config) | Engineering mappings |
| [`src/model`](../src/model) | SCL parser and runtime IEC 61850 model |
| [`src/bridges`](../src/bridges) | Modbus, SPA, and IEC 101/104 adapters |
| [`src/platform`](../src/platform) | Board-specific serial direction control |

```mermaid
sequenceDiagram
    participant Operator
    participant Gateway
    participant Model
    participant FieldDevice
    participant Client
    Operator->>Gateway: SCL and point mappings
    Gateway->>Model: Construct and validate attributes
    Gateway->>FieldDevice: Poll enabled points
    FieldDevice-->>Model: Value updates
    Client->>Gateway: Read or control request
    Gateway->>Model: Resolve mapped attribute
    Gateway->>FieldDevice: Dispatch configured command
    FieldDevice-->>Model: Readback
    Model-->>Client: Report or protocol update
```

Commands depend on the selected backend and configured mapping. Commission readback, failure handling, address ranges and device behavior with the target equipment. The process shares model state across protocols; it is not an independent persistent point database.

Network listeners and serial devices form the deployment boundary. Restrict access to trusted control networks, use the minimum necessary device permissions, and validate configurations before enabling physical outputs.
