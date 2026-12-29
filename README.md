# libPFS3 / FUSEpfs3 0.19.0-dev1

Native C library and Linux FUSE 3 driver for Amiga PFS images, including
raw images and RDB partitions. This product includes software developed by Michiel Pelt.

## AmiDisk Toolbox 0.18 development preview

Download the installer for your distribution and architecture from the
development branch Actions run. Ubuntu 24.04 (elementary OS 8) and Debian
13 (amd64/arm64) have separately built packages.

```sh
sha256sum -c SHA256SUMS
sudo apt install ./fusepfs3_*.deb
amidisk-toolbox
```

Use **New HDF** and select a filesystem profile. Classic PFS1 is for
standard Amiga compatibility. Large-file PFS2 is experimental and uses
4096-byte logical blocks over 512-byte RDB sectors. A large partition does
not require PFS2: a 64 GiB WHDLoad disk can use classic PFS1. The existing
64 GiB image creation cap and 4 GiB real-hardware profile cap remain until
larger layouts and real hardware are qualified. The format limits for
individual files are 4 GiB minus one byte (standard) and 512 GiB minus one
byte (explicit large-file mode; actual capacity is less). Older AmigaDOS
applications may fail above 2 GiB, and large-file access requires compatible
64-bit DOS packets. Native AmigaOS 3.2 application compatibility is not
established by the Linux tests.

RDB creation defaults to embedding a checksum-verified native PFS3AIO
handler. The package contains unmodified upstream normal and largefile
handlers, custom wrappers, native Amiga tools and guides under
`/usr/lib/amidisk/handlers`. See PROVENANCE.md and LICENSE in that directory.
This product includes software developed by Michiel Pelt. An emulator
expert may explicitly choose the external-handler option; a hardware
image requires an embedded handler. A bootable flag does not install an
OS. No ROMs are included. Do not enable indexed directories with
setindexing: the new indexed format is not supported for writing.

AmiDisk image verification checks both the core and independent checker,
and validates embedded handler chain structure at creation. These are
not proof that a native Amiga handler can mount or boot every generated
image. The optional `tests/toolbox_native.py` smoke test independently
extracts the RDB handler and uses 68k emulation to check root access,
native file write/read, and PFS2 large-file mode. A separate local native
64-bit DOS packet test read across 4 GiB in a Linux-created file. This
does not substitute for Amiberry/AmigaOS 3.2 application and boot tests. Existing image conversion/handler installation is not certified;
preserve originals and prefer creating a fresh image then copying files.

**Stop the emulator first** even for read-only access. Always eject before
resuming emulation. Write only to disposable or verified-backed-up HDFs.
Sparse HDFs still need room for growth, journal and backup. Large copy and
truncate operations can be expensive. Use a fresh filename for restore;
retain pending undo journals and recover the original inode in place.

AmiDisk Toolbox does not create a full-image backup when you enable writes.
Make and verify your own backup first, or use a disposable copy; the **Backups**
button opens the configured folder for manual backup management. The writable
mount still uses the transaction journal for interrupted-write recovery. The
standalone FUSE CLI retains its separate `--backup-dir` option.

## Indexed directory profiles (experimental)

PFS3 indexed roots can use standard or large-file geometry. The Linux reader
walks native directory chains; host mutations journal a repacked directory
with its index cleared, allowing the native handler to reindex it. This is
compatibility support, not an optimized Linux B-tree lookup. Only RDB emulator
images with verified indexing-capable handlers are offered in the creator.
Do not use older handlers or concurrently mount the same image in Linux and
AmigaOS. Work on disposable or independently backed-up copies.

## Release status

**Experimental development build based on RC3. Stop using RC2 for writes.** A Linux name containing a
colon could silently truncate or overwrite a different file. Structural
checks can miss this. Compare affected files against known-good backups.
Unmount before upgrading and restart any applications with embedded copies.
RC3 rejects colon-containing FUSE names with EINVAL. Use slash paths in
the CLI. The core also accepts an initial colon or a matching volume qualifier.

RC2 test history follows.  The new range API supports incremental writes beyond
128 MiB. A synthetic 512 MiB file passed the callback test on Debian 13 amd64.
A production driver build and partition probe passed locally. The Linux CI
mount job passed a 144 MiB copy and checksum after remount. See
[release notes](RELEASE-NOTES.md) for test scope and remaining qualification.

Read-only remains the default. Treat writes as experimental and use disposable
or verified-backed-up HDF copies. Passing these tests does not certify arbitrary
images, faulty hardware, or physical power-loss recovery.

## What changed

* Core public filesystem mutations stage their changes, publish a durable undo
  journal, apply them to the locked image, then commit. Failed staging changes
  nothing. Failed commits roll back or refuse further access pending recovery.
* FUSE open descriptors now share file state. Renaming a file or its parent
  updates the linked object; unlink/replacement detaches old descriptors instead
  of resurrecting their pathname. Replacement rename is one transaction.
* Writes commit synchronously before reporting success. Release has no delayed,
  unreportable final save. Append, truncate and size/data visibility are fixed.
* The library owns the image lock, so pfs3rw, pfs3tool and FUSE cooperate. Writers
  take an exclusive lock; readers share a read lock. Path/inode checks reject
  symlink and hardlink image aliases. This does not force an emulator or old
  third-party tool to honour the lock.
* The laboratory formatter refuses to overwrite an existing pathname.
* Shared-library ABI is now **libpfs3.so.1**. Rebuild consumers against the supplied
  header; do not substitute this for libpfs3.so.0 or for an embedded DOpen copy.

## Build and test on Debian / Raspberry Pi OS Trixie

Run from this extracted directory as your normal desktop user:

```sh
sudo apt install dpkg-dev build-essential pkgconf libfuse3-dev fuse3 python3
./build-and-test.sh
```

The script builds the real FUSE executable, runs the old core regression suite,
runs the new callback/transaction/locking regressions, and attempts a real mount
using only a newly-created synthetic test image. It then builds a Debian package
in `dist/`, using the machine's actual shared-library dependencies. It does NOT
install anything, alter your emulator configuration or use one of your HDFs.
A `diagnostics-0.19.0-dev1-*.zip` is produced even on a failure. A missing FUSE
kernel device is explicitly reported as SKIP, never as a passing mount test.

After a successful mounted test, installation is a separate deliberate step:

```sh
sudo apt install ./dist/fusepfs3_0.19.0~dev1-1_amd64.deb
```

Use the corresponding `arm64` filename when building on ARM64; no prebuilt ARM
binary is included. The source-only/library tests do not require FUSE headers:

```sh
make core
make test-core safety-test large-test
```

`tests/shim` is for callback tests only. Never add it to production include paths.
The safety suite builds the included independent checker and uses it for every
recovered outcome. A checker path can also be supplied explicitly using
`PFS3_INDEPENDENT_CHECKER=/absolute/path/to/pfs3check make safety-test`.

## Working with images

First stop the emulator and unmount any other instance using the same HDF.
An emulator and this driver must NOT independently access a changing raw image:
not even a Linux read-only mount is a coherent snapshot of an actively written
emulator image. Use a clean ownership hand-off or a consistent offline copy.

Probe, then use the partition index printed by the probe (RDB indices are
one-based; raw images need no partition argument):

```sh
./fusepfs3 --probe Work-copy.hdf
mkdir -p "$HOME/mnt/work"
./fusepfs3 Work-copy.hdf "$HOME/mnt/work"
# In another terminal, after finishing:
fusermount3 -u "$HOME/mnt/work"
```

The mount runs in the foreground. To mount a backed-up copy writable:

```sh
mkdir -p "$HOME/HDF-backups"
./fusepfs3 --read-write --backup-dir "$HOME/HDF-backups" \
  Work-copy.hdf "$HOME/mnt/work"
```

`--no-backup` is only for disposable copies. The direct pfs3rw CLI does not make
an automatic backup. `pfs3rw verify` and `cat` now open read-only.

## Undo journal and recovery - IMPORTANT

A sibling file such as `Work-copy.hdf.pfs3-undo` is intentional. Zero bytes means
clean; a nonempty journal means recovery may be required. **Do not delete it,
rename/move the image, or hand that image to Amiberry while recovery is pending.**
The journal is bound to the original device/inode/size, not merely its filename.
Copying an unrecovered image/journal pair elsewhere is not an automatic recovery
method; preserve the originals. A corrupt/wrong-identity journal fails closed.

With every mount/emulator closed, explicitly recover the original image:

```sh
./pfs3rw recover Work-copy.hdf
./pfs3tool verify Work-copy.hdf
```

Recovery handles interrupted transactions made by this version; it is NOT a
general repair tool for an HDF already damaged by an older writer.

Writable opens also recover before parsing the volume. A writable mount backs up
the recovered image, so recovery can occur before that mount creates a new backup;
retain the previous backup and original image/journal. Read-only opens refuse
pending recovery. Recovery first validates the entire journal and is restartable
if it is interrupted. The recovery command verifies the selected/default volume;
for an HDF with multiple partitions, inspect/verify each relevant partition too.
This is host-side recovery, NOT the Amiga PFS3 filesystem's own transaction format.

## Intentional limits

The FUSE and streaming CLI use 64-bit offsets with a volume-specific file
size limit. Large-file PFS2 support is experimental. The boundary test creates
disposable images, tests 2 GiB/4 GiB offsets, and checks rename, metadata,
truncate and independent structure verification. See CI for actual results. Use 128–256 KiB requests to
`pfs3_write_range` and `pfs3_read_range` on an existing regular file.
Each write commits separately. A failed copy can leave a valid prefix.
A single very large truncate or seek beyond EOF can still exceed the journal
budget because the gap must be zero-filled. Unlinking or replacing an open
file requires enough temporary host space for its contents.

`pfs3rw put` stages inputs over 16 MiB in a new root file before replacing
the destination. Leave room for both files. A crash can leave an
`lp3-*.tmp` file. Check recovery and contents before removing it. The CLI
`cat` command streams output. The whole-file C API requires bounded inputs; CLI append inputs are capped at 16 MiB. Use streaming put for larger complete files. Non-format pfs3rw commands accept a final --partition INDEX. Transactions permit at most 128 MiB of
touched 4 KiB pages (including metadata), using up to roughly 256 MiB of paired
page buffers, in addition to other file/cache allocations. Operations exceeding
these limits fail instead of bypassing recovery. Keep free space next to the HDF
for the journal and backup. The backing filesystem must support flock, rename,
file fsync and directory fsync; local Linux storage is the intended environment.

PFS3 large-file/rollover and special link semantics are not qualified. Exchange
rename is unsupported. The core API requires caller-side serialization; the
FUSE adapter provides it. Historical test-only tools such as pfs3probe, pfs3compat
and pfs3beta are retained for reproducibility, NOT recommended production writers.
Their direct legacy/staged-copy paths are not covered by the new in-place journal
protocol; install-runtime installs only fusepfs3, pfs3tool and pfs3rw.

Historical qualification documents describe 0.14.0, not certification of this
release. Original licences and attribution remain in LICENSE and NOTICE.
