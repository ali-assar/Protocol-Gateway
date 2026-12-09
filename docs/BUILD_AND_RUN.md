# Build and deploy

## Linux host

From the repository root, initialize the pinned library submodules and run `make native`. Use CMake 3.24 or newer. The host SDK and intermediate files are created under `build/`. The default executable links the IEC libraries statically and uses the system libxml2, Jansson and zlib. Run `make check` to build and test.

`IECSDK=/path/to/sdk` selects an external libIEC61850 installation with matching headers and libraries. If it uses shared libraries, configure the runtime loader for that installation. `IEC61850_HOST_LIBS` can override its link flags. Set `CC_NATIVE` to select the host compiler. Run `make clean` before changing compilers or SDKs.

## Dependency provenance

Both library revisions are recorded as Git submodule commits. The libIEC61850 pin follows an upstream development revision after v1.6.2.1 to include published MMS fixes, including [GHSA-5vjm-845q-jq84](https://github.com/mz-automation/libiec61850/security/advisories/GHSA-5vjm-845q-jq84). Review tagged upstream releases before changing this pin. The build applies [the IEC 60870 patch](../third_party/patches/lib60870-gateway.patch) to a generated copy of upstream lib60870 v2.4.1. The patch preserves the previous gateway library snapshot, including the serial transmit direction callback, symbol namespacing and added information objects. The default IEC 101/104 build disables the patch's OpenSSL backend. The checked-out submodule stays clean.
