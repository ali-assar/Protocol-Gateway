# Licensing options

The default build links the gateway to both IEC libraries. **GPL-3.0-only is the recommended public license for the combined gateway**, once the copyright holders approve it. The libraries' GPL notices permit version 3 or later, so the copyright holders could also choose **GPL-3.0-or-later** for the gateway. This document records the options. The project license is pending approval.

| Dependency | Pin | Licensing evidence |
| --- | --- | --- |
| libIEC61850 | `6e265c54af66ea686453b6d31c4dcce1cf7ad2bd` | [Upstream GPL and commercial terms](https://github.com/mz-automation/libiec61850/blob/6e265c54af66ea686453b6d31c4dcce1cf7ad2bd/README.md#commercial-licenses-and-support), [example source notice](https://github.com/mz-automation/libiec61850/blob/6e265c54af66ea686453b6d31c4dcce1cf7ad2bd/src/iec61850/server/model/model.c) |
| lib60870-C | `7a388e3e133999e1ca77ba7521d55d074b7cd2bc` (v2.4.1) | [Upstream dual licensing terms](https://github.com/mz-automation/lib60870/blob/7a388e3e133999e1ca77ba7521d55d074b7cd2bc/README.md#licensing), [example source notice](https://github.com/mz-automation/lib60870/blob/7a388e3e133999e1ca77ba7521d55d074b7cd2bc/lib60870-C/src/iec60870/cs104/cs104_slave.c) |

GPL software can be sold and used commercially. A permissive or proprietary license by itself does not satisfy the GPL terms for distribution of the combined binary. For a proprietary distribution, obtain commercial terms covering **both** libraries from MZ Automation and confirm rights to the gateway and the local IEC 60870 patch. Preserve each dependency's own license and copyright notices.

Before publishing under the GPL:

1. Confirm who owns the gateway, local library modifications, and imported files. Obtain approval for the chosen license and add the unmodified GPLv3 text at the root plus an explicit copyright and license notice. Leave upstream notices intact.
2. Keep the submodule revisions and local patch available, and identify the modified library sources and changes.
3. For each binary release, provide GPL-compliant access to the matching Corresponding Source. Include the gateway, exact IEC sources, local changes, and scripts needed to build and install the released program. Review the licenses and notices for any additional material bundled with the package. The native build also links the system SQLite library for the MMS event journal. Evaluate the GPLv3 Section 6 installation information requirement if distributing a covered User Product.

See [GPLv3 Sections 5 and 6](https://www.gnu.org/licenses/gpl-3.0.html#section5) for source and binary distribution conditions.
