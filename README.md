# LibPFS3 / AmiDisk Toolbox

**Create, browse and populate Amiga hard drives directly from Linux.**

## What is LibPFS3?

LibPFS3 is a native Linux library and FUSE driver for the Amiga Professional File System (PFS). It lets you open an Amiga hard drive image (HDF) in Linux, browse and copy files using your normal file manager, and write files back to the image without having to boot an Amiga or emulator first.

I originally developed LibPFS3 to make preparing my own Amiga hard drives easier. I've been using it myself without encountering issues in my own workflow, and I am sharing it in the hope that other Amiga users find it useful too.

A typical use is to create an HDF in **AmiDisk Toolbox**, fill it with your own Workbench files, WHDLoad games, demos or applications in Linux, then unmount it and attach it to Amiberry or AmiKit. You can also open and manage existing compatible PFS-formatted HDFs.

LibPFS3 is the filesystem backend. **AmiDisk Toolbox** is the graphical drive manager; **[DOpen](https://github.com/das-portal/DOpen)** is a companion dual-pane file manager that uses the same backend.

### Features

- Native Linux read-only and read/write access to compatible PFS disk images through FUSE.
- Create sparse HDFs, partition RDB hard drives and embed compatible native Amiga filesystem handlers.
- Support for standard PFS, large-file PFS and indexed directories, including indexed large-file volumes.
- Browse and copy files using normal Linux applications, with CLI tools for direct access and independent filesystem verification.
- Transaction recovery for interrupted Linux writes, with read-only mounting as the default.
- GUI tools for creating, mounting, inspecting and verifying images.
- Current emulator HDF creator supports capacities up to 64 GiB. A large drive filled with ordinary small files does not need the large-file handler.

## Current development version: 0.20.0-dev1

The latest development build integrates **[AmiKit PFS3AIO Revision '26 (26.0)](https://github.com/AmiKit/pfs3aio)**, compiled from pinned source and qualified against LibPFS3. Existing HDFs are not automatically upgraded, and previously verified compatible handlers can still be selected explicitly.

> **Development branch notice:** This is the repository's public landing page. The code on `main` is still the earlier 0.15.0-rc3 snapshot. Use the linked development package or explicitly check out the appropriate branch. The features and test results below apply to the qualified development builds, not to a plain checkout of `main`.

| Build | Source | Package and test results |
|---|---|---|
| **AmiDisk Toolbox GTK4** (recommended for desktop users) | [Development branch](https://github.com/das-portal/LibPFS3/tree/dev/0.20-amidisk-gtk4-pfs3aio26) | [Ubuntu 24.04 / elementary OS 8 AMD64 artifact](https://github.com/das-portal/LibPFS3/actions/runs/53184863683) |
| **AmiDisk Toolbox GTK4 – Debian 13 AMD64** | [Development branch](https://github.com/das-portal/LibPFS3/tree/dev/0.20-debian-pi) | [Debian 13 AMD64 artifact](https://github.com/das-portal/LibPFS3/actions/runs/53190922985/artifacts/18421982419) |
| **AmiDisk Toolbox GTK4 – Debian 13 ARM64** | [Development branch](https://github.com/das-portal/LibPFS3/tree/dev/0.20-debian-pi) | [Debian 13 ARM64 artifact](https://github.com/das-portal/LibPFS3/actions/runs/53190922985/artifacts/18420709810) |
| **AmiDisk Toolbox GTK4 – Raspberry Pi OS 64-bit (Trixie)** | [Development branch](https://github.com/das-portal/LibPFS3/tree/dev/0.20-debian-pi) | [Pi OS ARM64 artifact](https://github.com/das-portal/LibPFS3/actions/runs/53190922985/artifacts/18422059206) |
| LibPFS3 / Qt development build | [Development branch](https://github.com/das-portal/LibPFS3/tree/dev/0.20-pfs3aio26) | [Qualification run](https://github.com/das-portal/LibPFS3/actions/runs/53184535330) |
| Earlier 0.19.0-dev1 beta, including Debian 13 and ARM64 packages | [Development branch](https://github.com/das-portal/LibPFS3/tree/dev/0.19-indexed) | [Historical build artifacts](https://github.com/das-portal/LibPFS3/actions/runs/52580273378) |

The current GTK4 packages are built and tested for Ubuntu 24.04 / elementary OS 8 (AMD64) and Debian 13 Trixie (AMD64 and ARM64). The Debian builds passed native-architecture clean installation, dependency resolution, actual FUSE mounts on all four profiles, GTK4 HDF workflows, reinstallation and removal. The identical Debian ARM64 package also passed installation, all four mounted filesystem profiles, GTK4 self-tests, reinstall and removal in the userspace of the official Raspberry Pi OS Lite ARM64 image dated 2026-12-24, imported on a native ARM64 CI runner. This verifies the distribution userspace but not a physical Raspberry Pi boot, Pi-specific kernel, or desktop session. Debian 12 and 32-bit Raspberry Pi OS have not been qualified. Other distributions can build from source.

### Install the GTK4 package

Choose the artifact for your distribution and CPU architecture from the table above, then extract the ZIP. GitHub may require sign-in and artifacts can expire.

From the extracted directory containing the DEB and checksum manifest:

```sh
sha256sum -c SHA256SUMS
sudo apt install ./fusepfs3_*.deb
fusepfs3 --version
amidisk-toolbox
```

Install only the matching package after verifying its checksum. See the [GTK4 development guide](https://github.com/das-portal/LibPFS3/tree/dev/0.20-amidisk-gtk4-pfs3aio26) for source builds, CLI usage, backup guidance and recovery instructions.

## Testing and qualification

LibPFS3 has undergone extensive automated testing using disposable images, including execution of the actual Amiga 68k filesystem handlers.

The PFS3AIO '26 update passed two full qualification runs: one against the staged candidate, and another against the exact committed handler bytes. Each run exercised 20,000 mixed operations on each of the four filesystem profiles, using two deterministic seeds.

| Filesystem profile | Format's individual file size limit | Mixed operations across both runs | Result |
|---|---:|---:|---|
| Classic PFS1 | 4 GiB minus 1 byte | 40,000 | Passed |
| Large-file PFS2 | 512 GiB minus 1 byte | 40,000 | Passed |
| Indexed PFS3 | 4 GiB minus 1 byte | 40,000 | Passed |
| Indexed PFS3 + large files | 512 GiB minus 1 byte | 40,000 | Passed |
| **Total** | | **160,000** | **Passed** |

These are repeated qualification runs, not 160,000 unique randomly generated scenarios. File contents, directory structure and metadata were compared against expected results and checked independently. No corruption was detected in these test runs.

Further passed tests include:

- 115 upstream PFS3AIO regression tests, with zero failures.
- 927 transaction fault/recovery cases per full qualification run, plus native indexed-directory fault injection and forced process termination.
- Real Linux kernel FUSE mounting, writable copy and read-only remount.
- 4 GiB file-size boundary testing across all four profiles and 64-bit offset reads and writes.
- 64 GiB HDF fixture with data above 63 GiB.
- Execution of the real Amiga 68k handlers using AmiFUSE/VAMOS, including native indexed directories, hash collisions and host/native reindexing.
- Repeated interoperability between the previous qualified native handler, LibPFS3 and the '26 handler across all four profiles.
- Debian 13 AMD64 and ARM64 package build, full clean installation, reinstall/removal, mounted and GTK4 graphical workflow tests ([qualification run](https://github.com/das-portal/LibPFS3/actions/runs/53190922985)).
- Ubuntu/elementary package build, installation, reinstall and graphical workflow tests. The GTK4 GUI branch also passed its separate mounted-HDF, native-handler, large-file and package qualification.

Evidence: [initial qualification](https://github.com/das-portal/LibPFS3/actions/runs/53183957763) · [committed 0.20.0-dev1 qualification](https://github.com/das-portal/LibPFS3/actions/runs/53184535330) · [GTK4 qualification](https://github.com/das-portal/LibPFS3/actions/runs/53184863683) · [detailed qualification report](https://github.com/das-portal/LibPFS3/blob/dev/0.20-pfs3aio26/docs/PFS3AIO-26-QUALIFICATION.md).

## Which filesystem should I use?

For most Workbench and WHDLoad collections, **Classic PFS1** is a good starting point, even when the overall HDF is larger than 4 GiB. The 4 GiB limit applies to an individual file, not the entire partition. Choose large-file support only if individual files need to exceed this limit. Indexed PFS3 can improve native Amiga lookups in very large drawers, but requires an indexing-compatible handler.

LibPFS3 currently preserves indexed-volume compatibility by repacking and clearing the native index of a directory touched by a Linux write, allowing the native handler to rebuild it. It does not yet accelerate Linux lookups using the native index. Never use an older, incompatible `pfsdoctor` to repair an indexed volume.

## Quick start

1. Close your emulator and any other application accessing the image.
2. Open **AmiDisk Toolbox** and create a new HDF, or open an independently backed-up existing HDF.
3. Choose the desired filesystem profile and partition. Leave the verified bundled handler selected for new emulator images unless you have a particular reason to use another compatible handler.
4. Mount read-only to browse, or select read/write after checking your backup. Copy files using the Toolbox or your Linux file manager.
5. Unmount cleanly, verify every relevant partition, and only then attach the image to Amiberry or AmiKit.

A bootable HDF flag does not install AmigaOS. Supply your own legitimately obtained ROMs, operating system and other content.

## Safety and project status

Despite my own positive experience and the extensive passed tests, this remains a **development project**, not a guarantee against data loss. Please:

- Keep independent, verified backups of valuable images. The GUI does not create automatic full-image backups.
- Never access an image simultaneously from Linux and an emulator or another disk tool, even when browsing read-only.
- Do not remove a nonempty `.pfs3-undo` recovery journal or attach the image to an emulator while recovery is pending. Follow the [transaction recovery guide](https://github.com/das-portal/LibPFS3/blob/dev/0.20-pfs3aio26/docs/TRANSACTIONS.md).
- Use both filesystem checkers and compare important file contents or checksums, not only directory structure.
- Start field testing with disposable copies. Real Amiga hardware/controller compatibility, full Amiberry desktop workflows, native applications accessing files over 4 GiB and arbitrary damaged or unusual existing images still need broader validation. ADF and other filesystem types are outside LibPFS3's scope.

This is a personal-use project shared with the Amiga community. Feedback, reproducible bug reports, independent testing and contributions are welcome. There is no promised support or release schedule.

## Documentation and source

- [Current GTK4 user guide and source](https://github.com/das-portal/LibPFS3/tree/dev/0.20-amidisk-gtk4-pfs3aio26)
- [Core library development branch](https://github.com/das-portal/LibPFS3/tree/dev/0.20-pfs3aio26)
- [Transaction design and recovery](https://github.com/das-portal/LibPFS3/blob/dev/0.20-pfs3aio26/docs/TRANSACTIONS.md)
- [Indexed directory design](https://github.com/das-portal/LibPFS3/blob/dev/0.20-pfs3aio26/docs/INDEXED-PFS3-PLAN.md)
- [Original 0.15.0-rc3 README](https://github.com/das-portal/LibPFS3/blob/ee5436464e6a2305e7458add4f5cb19e0bb0e10c/README.md)

## Licence and attribution

This product includes software developed by Michiel Pelt. The original PFS3 work and Toni Wilen's PFS3AIO, including contributors to the AmiKit Revision '26 fork, underpin the native Amiga filesystem compatibility.

See the [licence](https://github.com/das-portal/LibPFS3/blob/dev/0.20-pfs3aio26/LICENSE), [original PFS3 licence](https://github.com/das-portal/LibPFS3/blob/dev/0.20-pfs3aio26/LICENSE-PFS3-ORIGINAL), [NOTICE](https://github.com/das-portal/LibPFS3/blob/dev/0.20-pfs3aio26/NOTICE) and [handler provenance](https://github.com/das-portal/LibPFS3/blob/dev/0.20-pfs3aio26/gui/handlers/PROVENANCE.md) for terms and redistribution requirements. Preserve the required notices and attribution in any forks or redistributed builds.
