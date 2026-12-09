# Mapped protocol controls

Protocol Gateway routes binary controls through configured bindings. It uses Modbus coil or register writes for Modbus devices and IEC 61850 control services for MMS IEDs.

| Command ingress | Modbus RTU/TCP output | Remote IEC 61850 MMS output |
| --- | --- | --- |
| Local IEC 61850 MMS server | Mapped control object | Explicit gateway control object |
| IEC 60870-5-101 | Configured single or double command | Configured single or double command |
| IEC 60870-5-104 | Configured single or double command | Configured single or double command |

GOOSE publishes model data. Use a mapped MMS, IEC 101, or IEC 104 control when the caller needs an acknowledgment and operation result.

## Enable an MMS output binding

MMS inputs are telemetry-only by default. To enable one remote control:

1. Set `"allow_controls": true` on the intended IED alias in the [MMS source configuration](CONCENTRATOR.md).
2. On the corresponding point map row, set `source=mms`, `remote_fc=ST`, the status and quality references, and `iec_control_path` to the remote **control object**, such as `FeederAProtection/XCBR1.Pos`. Use type 45 with single-point status or type 46 with double-point status. One remote control object can appear on one row, with separate IEC 101/104 addresses if needed.
3. Start with `--enable-mms-controls`. For writable IEC 104 rows, specify `--iec104-bind` for the intended control interface.
4. For local MMS ingress, run with a local SCL model and explicit `--mms-bind`. Optionally add `local_control_path` with that model's `Oper.ctlVal` attribute. The local object must define the standard Oper fields and `stVal`, `q` and `t`. The gateway mirrors upstream readback into the local object. A local object cannot be bound to both Modbus and MMS.

Remote IEC 101/104 rows require a matching select before execute by default. Set `iec_require_select=0` for an explicitly commissioned direct route. The gateway queries the IED's control model and uses direct or select-before-operate as required. It checks enhanced command termination when the IED supplies it, and requests interlocking and synchronism checks.

## Confirm the result

- MMS output routes reject test commands, expired or competing selections, invalid or stale quality, unreachable IEDs, and commands without a matching mapping. An MMS output requires a fresh upstream status and quality read before it operates. It rejects a request when the IED already reports the target state.
- IEC 101/104 activation confirmation means the request was accepted into the runtime queue. Positive activation termination follows matching readback. A rejection or timeout after acceptance returns negative termination. After an uncertain MMS result, the gateway reconnects before sending another command.
- For local MMS to remote IEDs, the gateway requests enhanced command termination when enabling a local control object that has no active control model. For already configured normal-security objects, verify the mirrored status after the MMS write response.
- Commands are memory-only and never enter the telemetry journal. Loss of the originating connection cancels queued MMS output work. A Modbus write is not retried when its reply is uncertain. An operation already sent to the IED may still take effect. For a timeout, check the device's actual state before issuing a new request.

The native IEC 101/104 command types are 45 and 46. Verify control models, interlocks, feedback polarity, serial link behavior, and error handling on the site devices before enabling live writes.
