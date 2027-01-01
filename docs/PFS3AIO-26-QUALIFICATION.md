# AmiKit Revision '26 development qualification

Source: [AmiKit/pfs3aio b7e2dfe](https://github.com/AmiKit/pfs3aio/tree/b7e2dfeb80d4915ecd25318c75e659c7a300b83d), built from pinned source using the upstream compiler container digest recorded in gui/handlers/PROVENANCE.md. This is not a byte-for-byte copy of the official release archive.

[Qualification run 53183957763](https://github.com/das-portal/LibPFS3/actions/runs/53183957763) tested the staged candidate based on commit d5c8a3284cb2287944e1d78dc02362b437468e34. Candidate artifact 18420085516 SHA-256: 06cf2589caa05f02df9c0b987acd1c8b4b50743c21816c9788331e575f109ad6. Committed handler bytes and hdf.py are those exact artifacts, checked with revision26-candidate-sha256.txt. Prior qualified handlers remain recognized for explicit profile-compatible use.

## Observed results

- AmiKit upstream host-compiled live regression suite: 115 passed, zero failed.
- Production CLI: all four profiles, 20,000 mixed operations per profile (10,000 on each of seeds 260001 and 260002), plus 2,000 per profile on seed 20261229; contents, metadata, tree and independent structure verified every 100 operations.
- Real kernel FUSE, indexed FUSE (333 retained files each), both standard and large-file 4 GiB boundaries across all four profiles; 64-bit offset writes/readback and independent checks passed.
- 64 GiB RDB fixture, payload above 63 GiB; independent structural checker corruption tests.
- 927 transaction-fault cases with independent checks; indexed native fixture-specific 51 checkpoint failures and 51 SIGKILL recoveries across standard and large-file indexed variants.
- Actual Amiga 68k code executed using AmiFUSE/VAMOS: all four embedded profiles, index conversion, 3,800-entry two-level index, collision lookup, hard-link guard and host modification/native reindex.
- Four profiles passed repeated old-handler -> LibPFS3 -> '26-handler interchange, including reverse handoff and precise file contents.
- Ubuntu 24.04 / elementary OS 8 package extraction, matching hashes, fresh installation, reinstall, and offscreen Toolbox self-test passed on staged candidate.

No core disk structure or transaction code changed for this handler refresh. The handler header comparison against the previous pin differed only by a new index capacity macro and comment. This does not imply every implementation detail is identical.

## Limits

Native compatibility was tested with actual 68k handler emulation, not a complete Amiberry desktop or physical Amiga. The host 4 GiB boundary tests are not native Amiga application tests with files over 4 GiB. Custom wrappers are built and checked against their payloads by upstream Hunk tools; old hardware controller loader behavior is not certified. Native pfsdoctor repair should be used only on backed-up disposable copies; do not use old pfsdoctor with indexed volumes. No automatic handler replacement on existing HDFs is performed. Keep emulator and Linux access mutually exclusive and retain independently verified backups. This is experimental, not a stable release. The committed version-number/package changes receive a second CI run against the committed bits, not rebuilt handlers.

