# Release checklist

- Confirm the root license with the copyright owner and retain dependency notices.
- Publish the cleaned branch to a new public repository. Historical site files, captures and generated executables were removed from the local branch history. The existing remote and any earlier copies may still contain the original history. A fresh clone of the cleaned branch is the release source.
- Build from a fresh recursive clone and run `make check`. Record the host compiler and both submodule commit IDs.
