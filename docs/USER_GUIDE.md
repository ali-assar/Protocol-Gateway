# Configure and run the gateway

```text
iec61850_csv_server <model.icd|model.cid> [mms_port] [options]
```

Select the target model with `--ied NAME` and `--ap NAME`. Use `--validate` to check the model, point map, and options before opening a listener or fieldbus. Run `./iec61850_csv_server --help` for the supported switches. MMS defaults to port 102. Use a high port for an unprivileged test and choose the listener address with `--mms-bind`.

## Choose a source

| Source | Configuration | Typical defaults |
| --- | --- | --- |
| Local IEC 61850 model | Omit fieldbus options and use `source=iec61850` for mapped points | No relay required |
| Modbus RTU | `--fieldbus modbus --serial /dev/ttyUSB0` | 115200 baud, 8N1 |
| Modbus TCP | `--fieldbus modbus --modbus-tcp HOST --modbus-port 502` | TCP port 502 |
| SPA serial | `--fieldbus spa --serial /dev/ttyUSB0` | 9600 baud, 7E1 |

For RS-485, use an adapter with automatic direction control or a serial port configured for direction control by the operating system. Choose one fieldbus per process. If IEC 101 runs alongside an active RTU or SPA bridge, give it a separate serial device. For SPA, obtain the slave, channel, category and data number from the relay's documentation. For Modbus, positive CSV addresses are one-based.

## Map points

Start with the [synthetic example](examples/demo-points.csv) and pass it with `--point-map`. The CSV links named model attributes to fieldbus and IEC 101/104 addresses. Configure interfaces, baud rates and network endpoints through the CLI or UCI.

| Columns | Purpose |
| --- | --- |
| `iec_status_path`, `source`, `enabled` | Model attribute in `IED/LD/LN.DO.DA` form, source selection, and whether to load the row |
| `iec101`, `iec104`, `status_type_id` | Enable each output and select the transmitted ASDU type |
| `iec101_ca`, `iec101_ioa`, `iec104_ca`, `iec104_ioa` | Protocol-specific addresses. Legacy `common_address` and `ioa` remain valid fallbacks |
| `modbus_type`, `modbus_address`, `modbus_device_id` | Modbus read binding for either transport |
| `spa_slave_id`, `spa_channel`, `spa_category`, `spa_data_number` | SPA read binding |
| `iec_control_path`, `command_type_id` | Optional write path and type. Supply the corresponding Modbus write binding or SPA command values |
| `cdc`, `scale`, `iec_quality_path`, `iec_timestamp_path` | Optional type, conversion, quality and time attributes |

Keep known addresses in the point map. SCL describes the IEC 61850 model and cannot establish the relay's Modbus or SPA addresses. Leave command columns blank for a read-only deployment. See the [IEC 101/104 guide](IEC60870.md) for type and feedback rules.

Existing sites may continue using `--map` for the legacy Modbus map and `--map-spa` for the legacy SPA map. To add IEC 101/104 addresses to a legacy map, use `--iec60870-map` with that map. Use the unified and legacy options in separate configurations.

## Publish GOOSE

Define `GSEControl` and its dataset in SCL. Configure the matching `Communication/GSE` entry for the selected IED and access point with the Ethernet destination, APPID and VLAN settings. Set `--goose-iface` to the intended interface and grant the process the raw Ethernet permission it needs.

With `--goose-wait-mms`, an MMS client enables the configured GoCBs using GoEna. Use `--no-goose-model` for tests that do not need GOOSE model objects. Confirm the dataset and Ethernet parameters on an isolated network before enabling publication.
