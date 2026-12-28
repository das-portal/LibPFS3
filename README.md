# libPFS3 / FUSEpfs3 0.17.0-dev3

Native C library and Linux FUSE 3 driver for Amiga PFS images, including
raw images and RDB partitions. This product includes software developed by Michiel Pelt.

## AmiDisk Toolbox development preview

The 0.16 image creator and 0.17 desktop interface ship together in the
**fusepfs3** Debian 13 package. Download the matching Actions archive, extract
it and open a terminal in the directory containing the package and SHA256SUMS.

~~~sh
sha256sum -c SHA256SUMS
sudo apt install "./fusepfs3_0.17.0~dev3-1_$(dpkg --print-architecture).deb"
amidisk-toolbox
~~~

Use **New HDF** to choose a fresh filename and total size. RDB images reserve
1 MiB and allow up to eight PFS3 partitions. Drag the dividers or enter sizes
in MiB. The emulator image limit is 64 GiB. Raw images hold one volume. New files
are sparse and need a host filesystem supporting hard links. Leave enough free
space for growth, the undo journal and a full backup.

For a separate games disk select **New HDF → WHDLoad data disk**. This
sets 64 GiB and a single non-bootable WHDLoad partition starting at DH1.
Choose a different free device number if DH1 is already in use. The default
leaves about 60.3 GiB available after metadata and free-space reserves.
A 32 GiB disk offers less than 30 GiB in some layouts. Keep a small boot
disk and use a large-disk capable controller and filesystem handler in
Amiberry. RDBs above 4 GiB use 16 heads and 128 sectors per track. This
changes volume capacity only. Individual writes to files exceeding the
driver's 2 GiB minus one byte file limit remain unsupported. The backup
skips zero blocks on sparse-capable filesystems and still reads back and
compares the whole image. Large images can take time to mount writable.

The Real Amiga profile is capped at 4 GiB and prepares an experimental A1200 IDE **image file**.
Provide your own trusted unpacked pfs3aio Hunk. A header and version check
does not authenticate code. RDB geometry is 16 heads and 32 sectors per track
with 512-byte sectors. Bootable sets a flag only. Install the OS separately.
For an emulator, configure full-drive RDB mode or a raw partition as appropriate
and supply a compatible filesystem if one is not embedded. No OS, ROM, handler
or physical device writer is supplied. Neither AmigaOS interoperability nor
real hardware boot has been qualified.

**Close the emulator first**, even for read-only browsing. Keep it closed
until unmounted. Open HDF, choose the partition and mount. Double-click
drawers to browse. Use Open in file manager to copy files out.
To import, use a disposable copy, tick Read & write before mounting and
confirm. Settings chooses the backup folder. Backups opens that folder.
To restore, unmount and copy a known-good .bak to a **new** .hdf filename.
Never overwrite a live image or discard an undo file.
The importer refuses duplicates and symlinks. A failed batch can leave a
partial copy. Check file contents independently. Close file manager windows
and unmount before changing volumes or launching an emulator.

Verify reads the selected unmounted volume with pfs3tool and pfs3check.
It cannot prove files contain the intended bytes. Save original checksums
for comparison. The desktop's recent image paths are stored in QSettings.
For diagnostics, launch from a terminal and retain any error message.
The CI mounted tests use disposable images exclusively.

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
A `diagnostics-0.17.0-dev3-*.zip` is produced even on a failure. A missing FUSE
kernel device is explicitly reported as SKIP, never as a passing mount test.

After a successful mounted test, installation is a separate deliberate step:

```sh
sudo apt install ./dist/fusepfs3_0.17.0~dev3-1_amd64.deb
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

The FUSE driver serves ranges up to a file size of 2 GiB minus one byte.
The largest tested file is 512 MiB. Use 128–256 KiB requests to
`pfs3_write_range` and `pfs3_read_range` on an existing regular file.
Each write commits separately. A failed copy can leave a valid prefix.
A single very large truncate or seek beyond EOF can still exceed the journal
budget because the gap must be zero-filled. Unlinking or replacing an open
file requires enough temporary host space for its contents.

`pfs3rw put` stages inputs over 16 MiB in a new root file before replacing
the destination. Leave room for both files. A crash can leave an
`lp3-*.tmp` file. Check recovery and contents before removing it. The CLI
`cat` command streams output. The whole-file C API and CLI append still
require bounded inputs. Transactions permit at most 128 MiB of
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
