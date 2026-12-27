# Transaction and ownership contract - 0.15.0-rc2

## Scope

The new storage layer wraps the public core write, append, truncate, mkdir,
remove, recursive remove, rename, replacement rename, comment and protection
operations. All their I/O goes through the staged overlay. Nested operations use
one outer transaction; an error aborts the whole outer operation. The formatter
only creates a new image exclusively and is not a transaction on existing media.
Legacy test tools that directly fwrite to image->fp are not covered; applications
must never use the public FILE pointer to bypass the library.

## Ordering

1. Hold an exclusive nonblocking flock on the exact image descriptor; validate
   the named file's device, inode, size and single-link identity. Keep that inode
   throughout every commit. Never replace the image with a different inode.
2. Stage touched 4 KiB pages, preserving before and after bytes. Reads consult the
   staged overlay. Save the volume's cached allocation state for abort.
3. Create an exclusive same-directory temporary journal. Write a complete header
   and each before-image, then fsync the journal.
4. Rename the complete journal to IMAGE.pfs3-undo and fsync its directory. Only
   after this succeeds may any image page be written. An interrupted unpublished
   .pfs3-journal-*.partial is an orphan, not recovery authority.
5. Apply all after-images; fsync the image.
6. Truncate the journal to zero and fsync it. This is the commit marker. Keep the
   empty marker rather than depending on successful persistence of an unlink.

The transaction boundary is one core API mutation / one FUSE write callback,
not an entire multi-write application save or cp command. A killed copy can leave
a valid prefix file; applications needing whole-file replacement must use a
temporary file followed by replacement rename.

Every logical mutation uses this same ordering; the directory-entry and free-space
changes in replacement rename are not separate externally visible commits.

## Error and restart rules

A staging or pre-publication failure leaves the image untouched. A published
journal followed by an uncertain directory sync stops access and leaves recovery
information, even though image writes have not started yet.

A failed image write/sync triggers rollback from before-images, then an image
fsync and journal clear. If any rollback step fails, poison the open image handle:
reject later access, preserve the journal and require a writable reopen. Never
continue applying new transactions over an unresolved previous journal.

If commit-marker clearing/sync fails after the image is fully synced, the caller
receives an error and the handle is poisoned. Depending on what persisted, restart
may see either the complete before-state or complete after-state. An error at this
boundary is NOT a guarantee that the operation had no effect. It is not legitimate
to report success or to continue issuing operations without checking/reopening.

Writable reopen validates the entire nonempty journal before writing any recovery
bytes, replays before-images, fsyncs the image, clears/fsyncs the journal, then
parses filesystem structures. Replay is idempotent: the journal stays authoritative
until clearing completes. Read-only open refuses a nonempty journal.

The tests cover injected EIO, partial/zero writes, EINTR retries, process SIGKILL,
failed rollback, interrupted recovery, corrupt/truncated/wrong-identity journals,
and complete image byte comparison. Process death is not a physical power cut;
this protocol assumes the host filesystem/storage honours fsync and ordered
rename persistence. Torn-sector hardware, lying drives and arbitrary post-sync
corruption are not proven safe by those tests. Keep backups.

## Journal format

Magic LP3UNDO1, followed by little-endian 64-bit device, inode, image size,
page count, record checksum, header checksum and reserved zero. Header size 64.
Each record contains a 16-byte little-endian offset/length pair and the exact
before-image (normally 4096 bytes; the final partial image page can be shorter).
Offsets must be ordered, distinct and in range. The complete length and hashes
are validated before recovery. Checksums are FNV-1a-64: accidental-corruption
checks, not cryptographic authentication against a malicious same-user actor.

## Ownership and use by AmiOS

Locks are advisory. All current library entry points cooperate; an emulator,
old library or arbitrary writer may not. Exactly one owner may modify the raw HDF.
A read-only Linux mount must not watch an independently changing emulator image.
Use clean unmount/flush/recovery before changing ownership, or take an offline
consistent copy. Neither libPFS3 nor a Wayland bridge turns PFS3 into a clustered
filesystem. Never boot the image in AmigaOS while an undo journal is pending.

The core API is not internally thread-safe: serialize all calls and use one live
volume view per image. The FUSE adapter serializes operations and shares linked
open-file state by anode. Unlinked/replaced-open file data survives in a detached
private temporary file until the last descriptor closes; it cannot accidentally attach to
an anode reused by a newly created file. Detached data does not survive driver
process death, and it does not consume PFS3 space after unlink. This is intentional
for this release and differs from a traditional on-disk orphan list.
