# 0.19.0-dev1 — experimental indexed directory support

Recognises native PFS3 indexed roots with and without extended file sizes.
The Linux driver reads the native directory chain and transactionally repacks
a changed indexed directory as a normal tag-zero chain, clearing its index.
The Amiga handler can rebuild the index. This is compatibility support,
not accelerated B-tree lookup or maintenance on Linux. Untouched directories
retain their indexes. The older raw diagnostic writers reject indexed volumes. Link/special-object
mutations are refused on volumes with packed directory extensions because
the host cannot safely maintain native link chains.

AmiDisk offers emulator-only indexed RDB profiles with verified handlers.
Use disposable HDF copies; never permit concurrent host and emulator access.
Independent checker and native interoperability tests are required before beta.

# 0.18.0-dev3 — diagnostic writer safety and manual backups

- Reject PFS2 large-file profiles in legacy raw-mutation diagnostics; use
  the journalled production API and the new `tests/profile_operations.py`
  regression instead. The previously damaged images are not repaired by this update.
- AmiDisk Toolbox no longer creates automatic full-image backups at mount time.
  Keep independently verified backups; recovery journalling remains enabled.
  Explicit standalone FUSE CLI backups remain supported.
- PFS1/PFS2 deterministic production CLI qualification checks exact file bytes,
  directory contents, sizes, protection bits and comments against a host model.

This is a development candidate, not a stable release. Indexed PFS3 directory
writes remain unsupported; native Amiberry/Workbench qualification on disposable
copies is still required. Never let the emulator and host mount write the same
image concurrently.

# 0.15.0-rc3 — pathname data-loss fix

Avoid writable use of RC2. Opening `/dir/foreign:victim` with truncation
could overwrite `/victim`. Both structural checkers passed on the damaged
test image. This was a valid filesystem update to the wrong object, so undo
recovery cannot restore the original. Compare with independent backups.

FUSE now rejects colon-bearing Linux names, including rename endpoints,
directory creation and extended attribute updates. The C API recognises
only a leading colon or a matching initial volume name as a qualifier.
Do not strip invalid characters and retry automatically.

New callback and mounted tests assert rejection and compare sentinel data.
Run `make test-core safety-test large-test` without libfuse development files.
Run `./build-and-test.sh` for full local testing with FUSE. Use new disposable
images. Preserve all independent RC2 evidence.

# libPFS3 and FUSEpfs3 0.15.0-rc2

This product includes software developed by Michiel Pelt.

## History and scope

The 0.14 audit found in-place write failures, lost edits between open
handles, stale paths after renaming open files and directories, rejected
replacement renames and inconsistent locking. RC1 introduced a shared
object per anode, coordinated image locks and a recoverable undo journal.
RC2 retains these protections while allowing files larger than 128 MiB.

The Linux driver and embedded library are the storage component of AmiOS.
DOpen, desktop presentation, the 68K launcher and the Amiberry bridge
are separate projects. Do not mount an HDF while an emulator has it open.
Keep the image and any nonempty .pfs3-undo sidecar together. Read
[the ownership and recovery instructions](docs/TRANSACTIONS.md) before use.

## RC2 evidence

On Debian 13 amd64, using disposable synthetic images:

| Check | Result |
| --- | --- |
| Library regression | 2,000 seeded operations passed |
| ASan and UBSan | 10,000 stress operations, callback groups and 512 MiB regression passed with leak detection disabled because the sandbox prevented LeakSanitizer |
| Original FUSE callback groups | 16 passed including 160 threaded writes |
| Lock and identity groups | 6 passed |
| Fault injection with separate pfs3check | 1,014 passed, 846 original and 168 committed outcomes, 142 automatic recoveries |
| 512 MiB FUSE callbacks | Fragmented allocation, 64 unaligned edits, injected write failure, full byte comparison after reopen, shrink and zero-filled gap passed |
| CLI replacement | 256 MiB random input matched streamed cat output and the image verified |
| Driver | Compiled with upstream libfuse 3.17.2 headers and matching runtime, version and RDB probe passed |

The callback suite uses a test shim. Local kernel mounting was skipped because
/dev/fuse was unavailable. The separate mounted CI job requires a live mount
and passed a 144 MiB write with SHA-256 after read-only remount on Ubuntu
24.04 in run 1. Both Debian architectures passed install and removal in that
run. A host permission error writing checksums was corrected by moving
checksum creation into the build container. Debian build jobs create
candidate packages independently. Check the jobs for the exact commit
before using their artifacts. Running ./build-and-test.sh locally generates
a diagnostic ZIP without using any pre-existing HDF.

## Before stable

1. Pass the kernel mount suite and Debian amd64 and arm64 package checks.
2. On disposable populated raw and RDB copies, record a baseline tree and
   checksums. Write files from Linux, unmount, and check the files and original
   tree with the Amiga handler. Write back under AmigaOS, shut down cleanly,
   then verify under Linux. Include fragmented and nearly full images.
3. Repeat mounted operations overnight. Interrupt the driver during writes
   on a scratch copy, recover with pfs3rw recover, verify and compare committed
   content. Synthetic fault injection does not simulate every storage failure.
4. Keep read-only as default. No qualification for PFS large-file extensions,
   unsupported link types, concurrent emulator use or physical power loss.
