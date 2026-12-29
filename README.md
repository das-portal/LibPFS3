# LibPFS3 / AmiDisk Toolbox

> **Branch note:** This is the default-branch landing page for the current beta on [`dev/0.19-indexed`](https://github.com/das-portal/LibPFS3/tree/dev/0.19-indexed). The code on `main` is still the earlier 0.15.0-rc3 snapshot. Use the beta downloads or explicit branch checkout below; the beta features and instructions do not apply to a plain main checkout. [Original 0.15.0-rc3 README](https://github.com/das-portal/LibPFS3/blob/ee5436464e6a2305e7458add4f5cb19e0bb0e10c/README.md).

**Create, browse and populate Amiga hard drives directly from Linux.**

LibPFS3 is a native C library and FUSE 3 driver for Amiga Professional File System (PFS) disk images. AmiDisk Toolbox is its graphical front end. The project began as a personal utility to make preparing Amiga hard drives for emulators such as Amiberry and AmiKit easier: create an HDF, fill it with your own Amiga files from Linux, unmount it and use it in the emulator. You do not need to boot an Amiga just to copy files onto a disk.

This is a personal-use project shared as a starting point for the community. Forks, further development, independent testing and contributions are welcome. There is no promise of ongoing maintenance, support or a release schedule.

> **Current beta: 0.19.0-dev1.** Experimental, not a stable release. Use a disposable image or an independently verified backup. Stop the emulator before any Linux access, including read-only browsing.

[Download beta builds and view tests](https://github.com/das-portal/LibPFS3/actions/runs/52580273378) · [DOpen companion file manager](https://github.com/das-portal/DOpen) · [Licence](https://github.com/das-portal/LibPFS3/blob/dev/0.19-indexed/LICENSE) · [Transactions](https://github.com/das-portal/LibPFS3/blob/dev/0.19-indexed/docs/TRANSACTIONS.md)

## Installation

### Recommended: Linux packages

Download the matching artifact from the Actions run above (GitHub may require sign-in; artifacts can expire). Extract the ZIP. Choose only the package for your operating system and architecture:

| System | Architecture | Artifact |
|---|---|---|
| Ubuntu 24.04 / elementary OS 8 | x86-64 (amd64) | `ubuntu-24.04-amd64` |
| Debian 13 / compatible 64-bit Raspberry Pi OS Trixie | x86-64 (amd64) | `debian-ubuntu-24.04` |
| Debian 13 / compatible 64-bit Raspberry Pi OS Trixie | ARM64 | `debian-ubuntu-24.04-arm` |

In the extracted directory containing the DEB and checksum manifest:

```sh
sha256sum -c SHA256SUMS
sudo apt install ./fusepfs3_*.deb
fusepfs3 --version
amidisk-toolbox
```

Only install the one matching package after its checksum passes. The package includes AmiDisk Toolbox, `fusepfs3`, `pfs3tool`, `pfs3rw`, the independent checker and native Amiga handlers. The Toolbox banner in this build still displays an older development version; use the actual binary version above to identify your build.

### Build from source

```sh
git clone --branch dev/0.19-indexed https://github.com/das-portal/LibPFS3.git
cd LibPFS3
sudo apt install git dpkg-dev build-essential pkgconf libfuse3-dev fuse3 python3 fonts-dejavu-core
# Ubuntu 24.04 / elementary OS:
sudo apt install python3-pyqt5 python3-pyqt5.qtsvg
# OR Debian 13 / Raspberry Pi OS Trixie:
# sudo apt install python3-pyside6.qtwidgets python3-pyside6.qtsvg
./build-and-test.sh
```

Run as your normal user. The script uses synthetic test images, attempts an actual FUSE mount, and builds a local DEB in `dist/` plus a diagnostics ZIP. It installs nothing and does not change emulator settings. A skipped mount test (no usable FUSE kernel device) is **not** a mounted-filesystem pass. Read the output before installing the locally built matching DEB with `sudo apt install ./dist/fusepfs3_*.deb` (ensure only one package is present).

For core-only development without FUSE headers:

```sh
make core
make test-core safety-test large-test
```

## Quick start: create a new Amiga drive

1. Open **AmiDisk Toolbox** from your applications menu or run `amidisk-toolbox`.
2. Click **New HDF**. Choose a new filename (existing images are not overwritten), capacity and the **Emulator** profile for Amiberry/AmiKit. A regular RDB image is the usual choice; raw single-partition images are for advanced workflows.
3. Choose a filesystem profile (see below). Add and name partitions as needed, and select bootable only if appropriate. The default RDB layout embeds a checksum-verified compatible native PFS3AIO handler. Keep that default unless you know your emulator's external-handler configuration.
4. Finish the wizard. Select the desired partition and **Verify**. Repeat for every partition you want to use.
5. With the emulator closed, select **Read & write**, click **Mount** and confirm the manual-backup warning. Drop files or directories into the Toolbox, or **Open in file manager** and copy them into the mounted partition. Double-click directories to browse; double-click `..` to go up. Keep Amiga `.info` companions with their files.
6. Close any file manager windows/programs using the mounted volume, click **Unmount**, wait until it is unmounted and verify the partition again. Then attach the HDF to your emulator as a hard drive, with an appropriate compatible native handler and the correct RDB configuration. For booting, you must supply and install your own licensed AmigaOS files and compatible ROMs. A bootable flag alone does not install an operating system.

To open an existing HDF, stop the emulator, make a verified offline copy, then choose **Open HDF** or drop the copy into the Toolbox. Read-only is the default. **Backups** opens a configurable folder for your manual backups; it does not create or restore a backup automatically. The UI uses ordinary mouse/keyboard navigation rather than a separate application shortcut bank.

## Which filesystem profile should I choose?

| Toolbox profile | Individual file limit (format) | Intended use |
|---|---:|---|
| Classic PFS1 | 4 GiB − 1 byte | Recommended starting point; standard compatibility, even for large partitions |
| Large-file PFS2 (experimental) | 512 GiB − 1 byte | Explicit large-file mode, 4096-byte filesystem blocks on 512-byte RDB sectors |
| Indexed PFS3 (experimental) | 4 GiB − 1 byte | Native indexed directories, standard geometry |
| Indexed PFS3 + large files (experimental) | 512 GiB − 1 byte | Native indexes plus large-file geometry |

These are format limits, not guarantees that a file that large fits on a given volume. The creator currently caps emulator HDFs at 64 GiB and the Real Amiga profile at 4 GiB; a large partition by itself does **not** require PFS2. Older AmigaDOS applications may fail above 2 GiB; large-file access requires compatible 64-bit DOS packets. Indexed creation is restricted to RDB emulator images with verified indexing-capable handlers. Linux currently repacks and clears the touched directory's native index during a journalled mutation, allowing the compatible Amiga handler to rebuild it; this is not a Linux B-tree performance optimisation. Do not use an older incompatible handler or manually switch indexing on arbitrary existing volumes. Prefer creating a fresh image and copying files instead of converting valuable existing images.

The bundled normal and large-file PFS3AIO handlers, custom wrappers, native tools and guides are documented in [handler provenance](https://github.com/das-portal/LibPFS3/blob/dev/0.19-indexed/gui/handlers/PROVENANCE.md). No ROMs or operating system are included. Real hardware and broad native application compatibility still need testing.

## Command-line reference

Installed commands are on your PATH; from a source build use `./` before each. Probe an offline image first. RDB partition indices are one-based, as shown by the probe. For raw volumes omit the partition selection (`pfs3tool` also accepts `--raw`).

```sh
fusepfs3 --probe Work-copy.hdf
pfs3tool partitions Work-copy.hdf
pfs3tool info Work-copy.hdf --partition 1
pfs3tool ls Work-copy.hdf / --partition 1
pfs3tool tree Work-copy.hdf / --partition 1
```

Mount a partition read-only:

```sh
mkdir -p "$HOME/mnt/work"
fusepfs3 --partition 1 Work-copy.hdf "$HOME/mnt/work"
# In another terminal, after closing open files and directories:
fusermount3 -u "$HOME/mnt/work"
```

The helper runs in the foreground. To mount an independently backed-up disposable copy writable, use:

```sh
fusepfs3 --partition 1 --read-write --no-backup Work-copy.hdf "$HOME/mnt/work"
# Copy files normally, close applications and unmount as above.
```

The standalone CLI can instead make a full-image backup using `--read-write --backup-dir "$HOME/HDF-backups"` (create that directory first). The GUI and DOpen deliberately skip this extra copy. Direct `pfs3rw` commands do not make one either.

Run direct commands only on unmounted images, with no emulator accessing them. For example, on a disposable RDB test image:

```sh
pfs3rw mkdir Work-copy.hdf /Transfer --partition 1
pfs3rw put Work-copy.hdf ./example.txt /Transfer/example.txt --partition 1
pfs3rw cat Work-copy.hdf /Transfer/example.txt --partition 1
pfs3tool extract Work-copy.hdf /Transfer/example.txt ./extracted.txt --partition 1
cmp ./example.txt ./extracted.txt
```

| Tool | Commands |
|---|---|
| `fusepfs3` | `--probe`, read-only (default), `--read-write`, `--backup-dir`, `--no-backup`, `--partition N`, `--version` |
| `pfs3tool` (read-only) | `partitions`, `info`, `ls`, `tree`, `verify`, `extract`; also supports partition name or raw selection |
| `pfs3rw` | `mkdir`, `put`, `cat`, `append`, `truncate`, `mv`, `rm` (optional recursive), `comment`, `protect` (hex byte), `verify`, `recover`, laboratory raw `format` |

Run each command without arguments for usage. Prefer the Toolbox wizard for new RDB emulator HDFs. Use slash paths in the CLI, not Linux filenames containing a colon.

## Verification and interrupted writes

The Toolbox **Verify** runs both the library traversal checker and the independent structural checker on the selected unmounted partition. A clean structure does not prove that file contents match what you intended to copy; compare files or checksums separately. The lightweight `pfs3tool verify` alone can miss malformed native index pointers, so use both checkers.

```sh
pfs3tool verify Work-copy.hdf --partition 1
pfs3rw verify Work-copy.hdf --partition 1
/usr/lib/amidisk/pfs3check --partition 1 Work-copy.hdf
```

For source builds the independent checker is at `extras/pfs3check-0.15.0/build/pfs3check`. Check every relevant partition; raw volumes use `--raw` for the independent checker.

A sibling `Work-copy.hdf.pfs3-undo` file is intentional. Zero bytes means clean; a nonempty journal may require recovery. **Do not remove it, move or rename the image, or give the image to Amiberry while recovery is pending.** The journal is bound to the original device/inode/size. Keep the original pair and previous backup. With every mount and emulator closed, recover the original in place:

```sh
pfs3rw recover Work-copy.hdf
```

Then run both checkers for all relevant partitions, and check your data against the previous backup before using the image. A writable open can recover a pending transaction before mounting; read-only opens refuse pending recovery. Recovery is for interrupted transactions made by compatible LibPFS3 versions; it is not a general PFS disk repair utility. Never delete the journal to bypass an error.

## Safety, limitations and testing

- Stop all emulator and other image access before any Linux mount or mutation. Cooperative file locking does not force other emulators or tools to honour it. Eject before resuming the emulator.
- Keep your own verified backup (or use a disposable copy). Sparse images still need host space for growth, journal, temporary files and backups; local storage supporting flock, rename and fsync is intended.
- The library stages individual transactions before durable commit. A multi-file copy can still fail partway through. Large writes/truncates can run out of journal budget; operations exceeding those limits fail rather than bypass recovery. Stream large input using `put`; CLI append is capped at 16 MiB. Transactions permit at most 128 MiB of touched 4 KiB pages (including metadata), using roughly 256 MiB of paired page buffers. A large replacement may need temporary space for both files; interrupted streamed puts can leave an `lp3-*.tmp` file. Verify recovery and contents before removing it. Unlink/replacement of an open file may require enough temporary host space for its contents.
- No guarantee for arbitrary pre-existing or damaged images, power-loss hardware, special link/rollover semantics or exchange rename. ADF and other filesystems are outside scope. **Stop using RC2 for writes**: the colon-path overwrite defect was fixed in RC3, but old affected images require comparison to known-good backups.
- The tested 0.19.0-dev1 commit is [013535b](https://github.com/das-portal/LibPFS3/commit/013535b74a48656fb3b0a0277fd95b6938e922ed). Six GitHub CI jobs passed, including actual Linux FUSE mounted regressions, handler emulation, large-file boundaries and package tests. Independent qualification exercised 80,000 four-profile mixed operations, 104,000 core operations, recovery fault cases and native indexed-directory interoperability using the 68k handler. No production corruption was found in those tests. Genuine existing AmiKit/Amiberry images, actual native applications above 4 GiB, long mounted soaks and real hardware still need field validation.

Beta testers: start with a small disposable HDF, copy known files in/out, unmount, compare checksums, verify all partitions and try the native emulator handoff. Report the OS, architecture, exact version, filesystem profile, image layout/size, relevant logs and reproduction steps. Share only disposable fixtures, never private or licensed contents.

## For developers / forks

- `src/pfs3.h`: public API; `src/pfs3.c`, `pfs3_write.c`, `pfs3_transaction.c`: core reader, writer and transaction handling. Shared ABI is `libpfs3.so.1`; rebuild consumers against the matching header.
- `src/fusepfs3.c`: production FUSE helper. The core requires caller-side serialization; the helper provides it. Use bounded ranges (128–256 KiB) with the range API. Do not put the callback-test shim into production builds.
- `gui/`: Qt Toolbox and image creator; `gui/handlers/`: native handlers and provenance.
- `extras/pfs3check-0.15.0/`: independent structural checker. `tests/`: synthetic, fault-recovery, profile, mounted and native-handler regressions. Historical diagnostic writers are not production tools.
- See [transaction design](https://github.com/das-portal/LibPFS3/blob/dev/0.19-indexed/docs/TRANSACTIONS.md), [indexed design](https://github.com/das-portal/LibPFS3/blob/dev/0.19-indexed/docs/INDEXED-PFS3-PLAN.md), [qualification notes](https://github.com/das-portal/LibPFS3/blob/dev/0.19-indexed/docs/QUALIFICATION-SUMMARY.md) and [CI workflow](https://github.com/das-portal/LibPFS3/blob/dev/0.19-indexed/.github/workflows/build.yml). Older qualification documents describe earlier versions, not current certification.
- Fork and develop in your own branch. Keep tests reproducible on disposable images, preserve failing fixtures and check both structural integrity and expected file bytes. Contributions and issue reports are welcome, but maintenance is best effort.

## Licence and attribution

This product includes software developed by Michiel Pelt. See [LICENSE](https://github.com/das-portal/LibPFS3/blob/dev/0.19-indexed/LICENSE), [original PFS3 licence](https://github.com/das-portal/LibPFS3/blob/dev/0.19-indexed/LICENSE-PFS3-ORIGINAL), [NOTICE](https://github.com/das-portal/LibPFS3/blob/dev/0.19-indexed/NOTICE) and [native handler provenance](https://github.com/das-portal/LibPFS3/blob/dev/0.19-indexed/gui/handlers/PROVENANCE.md) for terms and redistribution requirements. Preserve the required notices and attribution in any fork or redistributed build.
