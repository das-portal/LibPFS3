> HISTORICAL 0.14.0 RECORD. Not qualification of RC2. Read README.md and the current test report first.

# libPFS3 0.14.0 qualification summary

libPFS3 0.14.0 was green-lit after destructive read/write qualification on
disposable raw and RDB-partitioned HDF images.

## Images exercised

- Raw synthetic PFS images of 8, 16, 32 and 64 MiB.
- Generated 16 and 32 MiB RDB HDFs with non-zero partition offsets.
- A raw PFS fixture and an equivalent RDB-wrapped copy.
- A populated Apex System HDF containing a 271,466,496-byte PFS\1 partition,
  901 directories, 10,647 files and 247,801,689 bytes of existing data.

The real HDF exercised a non-zero RDB partition offset, 512-byte filesystem
blocks, 1024-byte reserved blocks, a four-block root cluster, split anodes and
directory extensions.

## Torture tests sustained

- Ten independent images completed 20,000 mixed create, overwrite, append,
  truncate, rename, move, delete and metadata operations with deterministic
  seeds.
- Deep directory trees, hundreds of directory entries and 800 tiny-file
  create/delete/reuse cycles.
- Empty files through multi-megabyte files, long names, punctuation, comments
  and Amiga protection bits.
- Same-directory and cross-directory moves, populated-directory moves, parent
  updates and rejection of descendant cycles.
- Directory expansion to 240 entries, pruning of 200 entries and regrowth by
  another 160 entries.
- Recursive removal of populated trees.
- Near-full images driven to roughly 95 percent and then zero usable free
  blocks, followed by 2,000 delete/recreate cycles on each of four images.
- Deliberate fragmentation and allocation of files larger than any individual
  free extent, including multi-anode and multi-extent read-back verification.
- Repeated close, reopen and complete filesystem audits.
- Forced process termination at multiple transaction stages.
- AddressSanitizer and UndefinedBehaviourSanitizer runs without detected memory
  or undefined-behaviour faults.

## Real-image preservation result

The populated Apex System HDF completed a full qualification cycle and five
reuse cycles. After removing all generated test content and restoring the donor
file:

- all 10,647 original files matched byte-for-byte;
- all 901 original directories remained present;
- file data again totalled exactly 247,801,689 bytes;
- data-block and reserved-block free counts returned exactly to their starting
  values; and
- existing directory metadata was preserved.

The source HDF was never modified; every write test used a disposable copy.

## Green-light boundary

The qualification supports libPFS3 read/write use on copied or backed-up
PFS\1/PFS\2 HDFs with exclusive single-writer access. PFS3 large-file mode,
simultaneous emulator/Linux writes and irreplaceable sole-copy images remain
outside the supported boundary.
