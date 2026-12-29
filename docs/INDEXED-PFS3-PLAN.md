# Indexed PFS3 qualification gate

Baseline: dev/0.18-stability, 0.18.0-dev3, remote commit
`72c067c171766fcff8bc9833f7a7086ad652ecb8`, CI run 52575699178
(all six jobs passed). The branch now implements the 0.19.0-dev1 compatibility approach below.
It is an experimental candidate: require the exact commit's CI and external
qualification before using valuable media.

Native reference: tonioni/pfs3aio commit
`28c409fcc118fe34cf650077480caed6e5887c86` (same pinned handler shipped in
Toolbox). Relevant upstream files: pfs3disk.h, directory.c (Ix* routines),
volume.c (root probing), dd_funcs.c (setindexing), pfsdoctor/standardscan.c
and tests/live/{setindexing,volume_probe,pfsdoctor_indexing}_live.c.

## Format facts

- RDB partition DosType PFS\3 does not imply an indexed root. Indexed root
  magic is 0x50465303 and MODE_INDEXING is 0x2000; require both together.
- Indexing is independent of MODE_LARGEFILE. Both classic and extended-size
  native profiles can become an indexed root. Preserve geometry validation.
- Upstream directory blocks are DB blocks. The first block's ownanode is
  the index anchor. Tags in not_used: IXT_INDEX=0xffff, IXT_ROOT=0xfffe,
  IXT_LEAF=0xfffd; ordinary blocks have tag zero.
- Native indexes are B+trees keyed by unsigned 32-bit name hash (multiply by
  33, add Amiga-international uppercased character). An index/root node
  has an empty first direntry (UWORD zero), UWORD count, then sorted pairs
  (U32 key, U32 anode). Leaves hold sorted entries. The first directory
  block retains any entries, outside the index tree.
- Native enumeration walks the anode chain, so a read-only implementation
  can use the linear representation rather than immediately needing a fast
  indexed lookup. Metadata nodes must not be presented as files. Explicitly
  handle native index_epoch and stale/dropped/incomplete indexing states.
- Indexing is native opt-in; older native handlers do not mount indexed roots.

## Gate A: native fixture and read-only enumeration

1. Extend the existing AmiFUSE/VAMOS native handler test to create actual
   indexed images using the pinned handler and native indexing action.
   Include indexed small/large directories, two-level root, collisions,
   stale or shadow-index states, and standard and large-file profiles.
   Keep generation deterministic and require evidence an index was built.
2. Accept matching indexed root magic/flag in the host reader with strict
   validation, preserving all write refusals (including FUSE and diagnostics).
   Validate ordinary entries and metadata-block boundaries; compare native
   manifests and bytes with host listing, extraction and FUSE read-only mount.
3. Adapt independent checker separately. Check allocation/reachability and
   index linkage, tag/count/key ranges, anchors, epochs and native stale states.
   Add deliberate corruption fixtures. Do not label an unvalidated index clean.

## Gate B: safe host mutation

Implemented journalled native-compatible index invalidation on touched
directories. This intentionally does not maintain B-tree acceleration on Linux. A plain
legacy dirblock rewrite can invalidate index references and free allocations.
Cover create/delete, rename within and between directories, case folding/hash
collisions, leaf splitting, two-level trees, anchor updates, abort and recovery,
directory removal, metadata and extended sizes. Native handler must read
host-written data, then write back and be reverified by host. Review changed
filesystem paths independently before enabling GUI format choice.

## Gate C: release qualification

Run production profile operations for all enabled profiles, actual kernel
FUSE mount tests, native interoperability, transaction fault injection and
large-file boundary tests. Compare file contents, names, metadata, allocation
and index structure. Keep unsupported states fail-closed. Measure name lookup
and enumeration separately; do not claim native indexing makes linear host
lookup faster without measurement. Only after successful qualification update
DOpen's embedded production backend and remove automatic full-HDF backups there.

No user images are required. The existing failed-dev2 images remain diagnostic
evidence, not repair candidates. Dev3 is the stable development fallback.
