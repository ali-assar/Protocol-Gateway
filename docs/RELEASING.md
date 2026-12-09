# Release checklist

- Confirm rights to the gateway, imported files, and local library patch. Add the approved root license and preserve dependency notices. See [licensing options](LICENSING.md).
- Publish the cleaned branch to a new public repository. Historical site files, captures and generated executables were removed from the local branch history. The existing remote and any earlier copies may still contain the original history. A fresh clone of the cleaned branch is the release source.
- Audit the branch and release artifacts for credentials and private engineering data. Share a fresh clone or release archives built from it.
- Run `make check` from a fresh recursive clone. Record compilers, SDK versions and the two submodule commit IDs. Check upstream [libIEC61850 advisories](https://github.com/mz-automation/libiec61850/security/advisories) and [lib60870 advisories](https://github.com/mz-automation/lib60870/security/advisories) for the exact pins before tagging.
- Add a maintainer contact for private security reports. Run the gateway on trusted control networks and restrict access to its network listeners.
- If distributing binaries, provide the matching source and notices as described in the licensing guide.
- Complete the [commissioning checks](VALIDATION.md) on any Linux systems or serial adapters you plan to support.
