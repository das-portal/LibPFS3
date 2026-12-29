# Checker design

## Trust boundary

`pfs3check` treats every byte in the image as untrusted. It performs explicit
big-endian reads, overflow checks, partition-bound checks, record-bound checks,
cycle detection, and finite traversal limits. It never casts on-disk bytes to
C structures.

It opens the image once in read-only mode and has no write or repair function.
The checker source does not compile or link `pfs3_write.c`.

## Independent consistency model

The checker builds three inventories:

1. All anodes allocated in every referenced AB block.
2. All anodes and reserved metadata clusters reachable from the root
   directory and metadata roots.
3. All file data extents reachable from directory entries.

It independently decodes the reserved and data bitmaps, then compares their
allocation state to those inventories. This catches both directions of a
mismatch:

- reachable objects marked free; and
- allocated objects that are unreachable.

The earlier libPFS3 writer verifier checked reachable directory clusters but
did not prove that every allocated reserved cluster was reachable. This design
adds that reverse comparison for the supported feature profile.

On indexed volumes the anode chain still determines directory ownership and
allocation. The checker separately cross-references current index pointers
against that chain and verifies hash ranges against the names read from DB
leaves. On-disk index associations from before the root extension's indexing
epoch have expired. The checker validates their metadata layout and checks the
physical directory records and allocation independently.

## Failure policy

Definite inconsistency produces exit status 1. A feature whose complete
allocation graph is not understood produces exit status 2 and no clean
verdict. This is intentional: safe refusal is preferable to declaring an
uncovered filesystem clean.

Repair is excluded from 0.15.0. Detection, diagnostics, and corruption-fixture
coverage should stabilize before any repair planner is written. A future
repair implementation should produce a plan and mutate only a copy by default.

## Test model

The regression suite includes clean raw, RDB, and super-index fixtures plus
independent corruptions of counters, allocation bitmaps, anodes, directory
blocks, chains, and image length. It hashes a clean fixture before and after a
full check to prove the checker did not modify it.

`fuzz_smoke.py` performs 500 deterministic malformed and truncated image runs,
requiring controlled exit status and no abnormal termination. This is a smoke
fuzzer, not a replacement for long-running coverage-guided fuzzing.
