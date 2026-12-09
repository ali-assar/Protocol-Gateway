# Release preparation

1. Select the root project license with the copyright owner and review dependency redistribution obligations.
2. Review engineering examples and repository history for customer data, credentials and private network details. Ignore rules do not remove historical content.
3. Preserve the local IEC 60870 modifications as reviewed patches or a maintained public fork before converting that dependency to a submodule. Do not silently substitute upstream code.
4. Build from a clean recursive clone on the supported host and target SDK.
5. Run mapping validation, protocol tests and the report test plan. Record which tests require physical equipment.
6. Commission serial timing, command feedback, reconnects and protocol interoperability on representative hardware.
7. Tag only after recording compiler, dependency revisions and target image versions.

Do not treat local test notes as certification evidence. No public release or remote push is performed by repository cleanup alone.
