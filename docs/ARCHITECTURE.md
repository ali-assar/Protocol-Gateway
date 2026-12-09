# Architecture

`main.c` parses configuration and controls startup. `icd_parser.c` reads SCL XML; `model_iec.c` constructs the runtime model. `mapping.c` loads engineering mappings. Bridge modules translate field values and commands against that model.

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
