# Changelog

## 0.15.0 - 2026-08-04

- Added the first independent, read-only `pfs3check` implementation.
- Added raw and RDB partition discovery and validation.
- Added anode, directory, file extent, data bitmap, and reserved bitmap audits.
- Added reverse reachability checks for orphaned data blocks, reserved
  clusters, and anodes.
- Added full file-data reads by default with a metadata-only option.
- Added clean, redistributable raw, RDB, and super-index test fixtures.
- Added corruption regression tests and 500-case malformed-image smoke fuzzing.
- Added explicit unsupported-feature refusal and stable exit statuses.
