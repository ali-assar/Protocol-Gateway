# Release checklist

- Confirm the root license with the copyright owner and retain dependency notices.
- Review historical revisions before publishing. The current tree excludes engineering assets previously committed under names such as `*.cid`, `mapping_*.csv`, `*.xlsx`, `config.json` and `commdata.txt`. A push of the existing branch would still include those revisions. Prepare an approved public history if these assets are private.
- Build from a fresh recursive clone and run `make check`. Record the host compiler and both submodule commit IDs.
