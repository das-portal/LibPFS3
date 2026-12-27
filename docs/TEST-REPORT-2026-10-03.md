# libPFS3 / FUSEpfs3 0.15.0-rc1 test report

Date: 3 October 2026. Environment: Debian 13 x86-64, GCC 14.2.0.
Baseline: original libpfs3-fusepfs3-0.14.0-source.zip, SHA-256
5b04a5794cdca6b2318e65101d13ef1caa5cb901086de7b03eb57743b518c0bf.

## Results

| Check | Result | Evidence |
|---|---|---|
| Production core, CLI, static/shared library compilation | PASS | core-build.log / updated-build.log |
| Original callback audit reproductions | PASS: XYAA preserved; rename and append correct | audit-callbacks-fixed.log |
| New callback regression | PASS: 16 groups, including 160 threaded writes | regression-callbacks.log |
| Transaction failure/interruption sweep | PASS: 761 checked image outcomes | safety-regression-final.log |
| Independent structural checker after each outcome | PASS: 761/761 | safety-regression-final.log |
| Image lock / alias / formatter checks | PASS: 6 groups | locking-regression.log |
| Original core suite, compatibility and 2,000-operation stress | PASS | original-regression-final.log |
| ASan + UBSan callback tests, leak checks enabled | PASS: 16 groups | sanitize-callbacks.log |
| ASan + UBSan complete fault sweep | PASS: 761 outcomes; no sanitizer diagnostic | sanitize-faults-full.log |
| ASan + UBSan seeded stress | PASS: 10,000 operations, 3 cycles | sanitize-stress.log / sanitize-stress-summary.txt |
| Target build script dependency-failure/diagnostic path | PASS: clear nonzero exit and ZIP | target-script-preflight.log |
| Real kernel/libfuse mounted regression | SKIPPED: no /dev/fuse or fusermount3 | mounted-regression.log |
| Real FUSE executable build in authoring environment | NOT RUN: no libfuse3-dev | target-script-preflight.log |
| ARM and AmigaOS interoperability | NOT RUN | Requires target hardware/emulator |

## What the transaction count means

Eleven operation classes were exercised: overwrite, cross-directory rename,
replacement rename, mkdir, deletion, recursive deletion, append, extending
truncate, comment, protection and directory move. For each operation every reached
checkpoint was separately failed and interrupted with SIGKILL. The sweep includes
217 checkpoint-error cases, 217 process-kill cases, 303 partial/zero/EINTR pwrite
cases, 22 persistent-write/rollback-failure cases and two extra checked recovered
outcomes. Additional malformed-journal refusal assertions are not each counted as
a separate recovered image outcome.

All 761 reopened images exactly matched a complete pre-operation or complete
post-operation byte image: 638 before-states and 123 after-states. Time was fixed
in the harness to make full-image comparison deterministic. Writable opens
performed recovery 109 times. Every outcome also passed the separate pfs3check
program; that checker does not link to libpfs3. Four journal corruptions (header,
truncation, payload and identity) were rejected before recovery changed any bytes.
A recovery process was killed and then restarted to demonstrate idempotence.

The sanitizer run repeated the complete fault sweep without the optional external
checker, because the normal run already performed all 761 external checks.
All test data were freshly generated synthetic images. No original user HDF was
modified. This is not a physical power-loss, torn-sector or controller-failure
qualification, and it does not prove safety for every possible PFS3 image.

## Callback test scope

The tests include the real src/fusepfs3.c callback code, compiled against a tiny
explicitly labelled test header. They execute the callback algorithms, not an
emulated Linux mount. They cover two writers, case aliases, zero-length writes,
file and parent-directory rename, replacement of an open destination,
unlink/recreate with reused anodes, append, truncate, immediate size/data
visibility, unsupported rename flags, directory restrictions, access modes,
limits, interleaved threads, synchronous error reporting, read-only refusal and
cache cleanup/reopen verification. The new mounted_regression.py exercises the
actual host/kernel path when run on the target PC; it has not run here.

## Packaging and remaining boundary

The delivered prebuilt host bundle contains only libPFS3 core libraries, the
header, pfs3tool and pfs3rw. It does not contain a fake or shim-linked FUSE driver.
The full source includes build-and-test.sh, which builds real FUSE locally,
runs tests, attempts a disposable mounted test, collects diagnostics, and builds
a locally linked Debian package without installing it. The successful target
build/package path itself remains untested in this dependency-limited environment.

Old qualification results retained in the source archive are historical 0.14.0
records, not additional validation of this release. Read README.md for resource,
performance, image ownership, special-file and recovery limitations. Library ABI
is 1; embedded/dynamically linked consumers need an intentional source rebuild.
