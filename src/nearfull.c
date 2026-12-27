#define PFS3_FULLTEST_NO_MAIN 1
#include "fulltest.c"

#define NF_TARGET_FREE_PERCENT 5u
#define NF_REUSE_CYCLES 2000u
#define NF_AUX_MAX 32u

static unsigned nf_aux_count;
static uint64_t nf_aux_size[NF_AUX_MAX];
static uint32_t nf_aux_seed[NF_AUX_MAX];
static bool nf_aux_present[NF_AUX_MAX];

static void aux_name_nf(unsigned index, char output[16])
{
    snprintf(output, 16u, "NFF%03u.DAT", index);
}


static bool largest_free_run_nf(struct pfs3_volume *v, uint32_t *start_out,
                                uint32_t *count_out, struct pfs3_error *e)
{
    uint32_t first = v->root.last_reserved + 1u;
    uint32_t last = v->root.disksize_blocks;
    uint32_t best_start = 0u, best_count = 0u;
    uint32_t run_start = 0u, run_count = 0u;
    uint32_t b;

    for (b = first; b < last; ++b) {
        bool is_free;
        if (!bitmap_is_free(v, b, &is_free, e)) return false;
        if (is_free) {
            if (run_count == 0u) run_start = b;
            ++run_count;
            if (run_count > best_count) {
                best_start = run_start;
                best_count = run_count;
            }
        } else {
            run_count = 0u;
        }
    }
    *start_out = best_start;
    *count_out = best_count;
    return true;
}

static bool open_existing_slots_nf(struct test_state *s)
{
    unsigned slot;
    for (slot = 0u; slot < SLOT_COUNT; ++slot) {
        char name[16];
        struct raw_entry entry;
        bool found;
        slot_name(slot, false, name);
        if (!find_root_entry(&s->volume, name, &entry, &found, &s->error) || !found) {
            snprintf(s->error.message, sizeof(s->error.message),
                     "required prior-test file %s is missing", name);
            return false;
        }
        s->slots[slot].variant_b = false;
        s->slots[slot].size = entry.size;
        s->slots[slot].seed = UINT32_C(0x5f000000) + slot;
        s->slots[slot].protection = entry.protection;
        s->slots[slot].comment_b = false;
    }
    return true;
}

static bool audit_nf(struct test_state *s, const char *phase, bool contents)
{
    struct verify_ctx summary;
    if (!sync_image(&s->image) ||
        !full_audit(&s->volume, contents, &s->error, &summary)) return false;
    printf("PASS %-18s files=%" PRIu64 " dirs=%" PRIu64
           " bytes=%" PRIu64 " free=%" PRIu32 "\n",
           phase, summary.files, summary.dirs, summary.bytes,
           s->volume.root.blocks_free);
    return full_reopen(s);
}


static bool root_dir_blocks_nf(struct test_state *s, uint32_t *blocks_out)
{
    struct real_chain chain = {0};
    if (!load_chain(&s->volume, PFS3_ANODE_ROOTDIR, &chain, &s->error)) return false;
    *blocks_out = chain.total_blocks;
    chain_reset(&chain);
    return true;
}

static bool directory_growth_nf(struct test_state *s)
{
    uint32_t before_blocks, after_blocks, final_blocks;
    uint32_t before_reserved;
    unsigned created = 0u;
    char name[16];

    if (!root_dir_blocks_nf(s, &before_blocks)) return false;
    before_reserved = s->volume.root.reserved_free;
    for (created = 0u; created < 96u; ++created) {
        snprintf(name, sizeof(name), "NFD%03u.TMP", created);
        if (!create_file_full(&s->volume, name, 0u,
                              UINT32_C(0x9f000000) + created,
                              0u, "libpfs3 directory growth", &s->error)) return false;
        if (!root_dir_blocks_nf(s, &after_blocks)) return false;
        if (after_blocks > before_blocks) {
            ++created;
            break;
        }
    }
    if (created == 0u || created > 96u || after_blocks <= before_blocks) {
        snprintf(s->error.message, sizeof(s->error.message),
                 "root directory did not extend within bounded test");
        return false;
    }
    printf("  extended root directory from %" PRIu32 " to %" PRIu32
           " blocks after %u temporary entries\n",
           before_blocks, after_blocks, created);
    if (!audit_nf(s, "directory expanded", false)) return false;

    for (unsigned i = 0u; i < created; ++i) {
        snprintf(name, sizeof(name), "NFD%03u.TMP", i);
        if (!delete_file_full(&s->volume, name, &s->error)) return false;
    }
    if (!audit_nf(s, "directory pruned", false) ||
        !root_dir_blocks_nf(s, &final_blocks)) return false;
    if (final_blocks != before_blocks ||
        s->volume.root.reserved_free != before_reserved) {
        snprintf(s->error.message, sizeof(s->error.message),
                 "directory growth resources were not fully reclaimed "
                 "(blocks %" PRIu32 "->%" PRIu32 ", reserved %" PRIu32 "->%" PRIu32 ")",
                 before_blocks, final_blocks, before_reserved,
                 s->volume.root.reserved_free);
        return false;
    }
    return true;
}

static bool fill_phase_nf(struct test_state *s, uint32_t target_free, uint32_t acceptable_free)
{
    unsigned slot;
    for (slot = 0u; slot < SLOT_COUNT && s->volume.root.blocks_free > target_free; ++slot) {
        char name[16];
        uint32_t run_start, run_count;
        uint32_t need = s->volume.root.blocks_free - target_free;
        uint32_t blocks;
        uint64_t size;
        uint32_t seed = UINT32_C(0x6f000000) + slot;

        if (!largest_free_run_nf(&s->volume, &run_start, &run_count, &s->error)) return false;
        (void)run_start;
        if (run_count == 0u) break;
        blocks = need < run_count ? need : run_count;
        if (blocks > 8192u) blocks = 8192u; /* 4 MiB chunks encourage fragmented near-full coverage */
        if (blocks == 0u) break;
        size = (uint64_t)blocks * s->volume.fs_block_size - (slot * 37u + 1u);
        slot_name(slot, false, name);
        if (!rewrite_file_full(&s->volume, name, size, seed, &s->error)) return false;
        s->slots[slot].size = size;
        s->slots[slot].seed = seed;
        printf("  filled %-10s %10" PRIu64 " bytes (%" PRIu32 " blocks)\n",
               name, size, blocks);
    }
    /* A fragmented mature volume may not have enough large contiguous runs
     * to consume the target using only six files. Add bounded temporary
     * filler files, each using the current largest available run. */
    while (s->volume.root.blocks_free > target_free && nf_aux_count < NF_AUX_MAX) {
        char name[16];
        uint32_t run_start, run_count;
        uint32_t need = s->volume.root.blocks_free - target_free;
        uint32_t blocks;
        uint64_t size;
        uint32_t seed = UINT32_C(0x8f000000) + nf_aux_count;
        if (!largest_free_run_nf(&s->volume, &run_start, &run_count, &s->error)) return false;
        (void)run_start;
        if (run_count == 0u) break;
        blocks = need < run_count ? need : run_count;
        if (blocks > 8192u) blocks = 8192u;
        if (blocks == 0u) break;
        size = (uint64_t)blocks * s->volume.fs_block_size -
               (1u + ((nf_aux_count * 53u + 18u) %
                       (s->volume.fs_block_size - 1u)));
        aux_name_nf(nf_aux_count, name);
        if (!create_file_full(&s->volume, name, size, seed, 0u,
                              "libpfs3 near-full filler", &s->error)) return false;
        nf_aux_size[nf_aux_count] = size;
        nf_aux_seed[nf_aux_count] = seed;
        nf_aux_present[nf_aux_count] = true;
        printf("  filled %-10s %10" PRIu64 " bytes (%" PRIu32 " blocks)\n",
               name, size, blocks);
        ++nf_aux_count;
    }
    if (s->volume.root.blocks_free > acceptable_free) {
        snprintf(s->error.message, sizeof(s->error.message),
                 "bounded filler set could not reach near-full threshold: free=%" PRIu32
                 " target=%" PRIu32 " acceptable=%" PRIu32,
                 s->volume.root.blocks_free, target_free, acceptable_free);
        return false;
    }
    if (s->volume.root.blocks_free > target_free)
        printf("  NOTE: fragmentation limited fill to %" PRIu32 " free blocks (acceptable threshold %" PRIu32 ")\n",
               s->volume.root.blocks_free, acceptable_free);
    return true;
}

static bool delete_alternating_nf(struct test_state *s)
{
    unsigned slot;
    for (slot = 1u; slot < SLOT_COUNT; slot += 2u) {
        char name[16];
        slot_name(slot, false, name);
        if (!delete_file_full(&s->volume, name, &s->error)) return false;
        s->slots[slot].size = 0u;
        printf("  deleted %s to create a reusable hole\n", name);
    }
    for (slot = 1u; slot < nf_aux_count; slot += 2u) {
        char name[16];
        aux_name_nf(slot, name);
        if (!delete_file_full(&s->volume, name, &s->error)) return false;
        nf_aux_present[slot] = false;
        printf("  deleted %s to create a reusable hole\n", name);
    }
    return true;
}

static bool multi_extent_probe_nf(struct test_state *s, uint32_t target_free)
{
    char name[16], comment[32];
    struct raw_entry entry;
    struct real_chain chain = {0};
    bool found;
    uint32_t run_start, run_count;
    uint32_t reserve, available, extra, blocks;
    uint64_t size;
    const unsigned slot = 1u;
    const uint32_t seed = UINT32_C(0xa6000001);

    if (s->slots[slot].size != 0u) {
        snprintf(s->error.message, sizeof(s->error.message),
                 "multi-extent probe slot was not deleted");
        return false;
    }
    if (!largest_free_run_nf(&s->volume, &run_start, &run_count, &s->error))
        return false;
    (void)run_start;
    reserve = target_free;
    if (reserve < s->volume.root.always_free + 32u)
        reserve = s->volume.root.always_free + 32u;
    if (s->volume.root.blocks_free <= reserve) {
        snprintf(s->error.message, sizeof(s->error.message),
                 "not enough headroom for multi-extent probe");
        return false;
    }
    available = s->volume.root.blocks_free - reserve;
    if (available <= run_count) {
        snprintf(s->error.message, sizeof(s->error.message),
                 "fragmentation did not leave enough separated free space for a multi-extent file "
                 "(available=%" PRIu32 " largest-run=%" PRIu32 ")",
                 available, run_count);
        return false;
    }
    extra = available - run_count;
    if (extra > 8192u) extra = 8192u;
    if (extra == 0u) extra = 1u;
    blocks = run_count + extra;
    size = (uint64_t)blocks * s->volume.fs_block_size - 211u;
    slot_name(slot, false, name);
    slot_comment(slot, false, comment);
    if (!create_file_full(&s->volume, name, size, seed, 0u, comment, &s->error) ||
        !find_root_entry(&s->volume, name, &entry, &found, &s->error) || !found ||
        !load_chain(&s->volume, entry.anode, &chain, &s->error)) {
        chain_reset(&chain);
        return false;
    }
    if (chain.count < 2u || chain.total_blocks != blocks) {
        snprintf(s->error.message, sizeof(s->error.message),
                 "multi-extent probe used %zu extents and %" PRIu32
                 " blocks; expected at least two extents and %" PRIu32 " blocks",
                 chain.count, chain.total_blocks, blocks);
        chain_reset(&chain);
        return false;
    }
    printf("  multi-anode %-10s %10" PRIu64 " bytes (%" PRIu32
           " blocks across %zu extents; prior largest run %" PRIu32 ")\n",
           name, size, blocks, chain.count, run_count);
    chain_reset(&chain);
    s->slots[slot].size = size;
    s->slots[slot].seed = seed;
    return verify_slot(&s->volume, slot, &s->slots[slot], &s->error) &&
           audit_nf(s, "multi-anode file", false);
}

static bool refill_deleted_nf(struct test_state *s, uint32_t target_free)
{
    unsigned slot;
    for (slot = 1u; slot < SLOT_COUNT; slot += 2u) {
        if (s->slots[slot].size != 0u) continue;
        char name[16], comment[32];
        uint32_t run_start, run_count;
        uint32_t blocks;
        uint32_t slots_left = (SLOT_COUNT - slot + 1u) / 2u;
        uint32_t need;
        uint64_t size;
        uint32_t seed = UINT32_C(0x7f000000) + slot;
        if (!largest_free_run_nf(&s->volume, &run_start, &run_count, &s->error)) return false;
        (void)run_start;
        need = s->volume.root.blocks_free > target_free
             ? s->volume.root.blocks_free - target_free : 1u;
        blocks = need / (slots_left ? slots_left : 1u);
        if (blocks == 0u) blocks = 1u;
        if (blocks > run_count) blocks = run_count;
        if (blocks > 98304u) blocks = 98304u;
        if (blocks == 0u) {
            snprintf(s->error.message, sizeof(s->error.message),
                     "no fragmented hole available for slot %u", slot);
            return false;
        }
        size = (uint64_t)blocks * s->volume.fs_block_size -
               (1u + ((slot * 113u + 16u) %
                       (s->volume.fs_block_size - 1u)));
        slot_name(slot, false, name);
        slot_comment(slot, false, comment);
        if (!create_file_full(&s->volume, name, size, seed, 0u, comment, &s->error)) return false;
        s->slots[slot].size = size;
        s->slots[slot].seed = seed;
        printf("  reused  %-10s %10" PRIu64 " bytes (%" PRIu32 " blocks)\n",
               name, size, blocks);
    }
    for (slot = 1u; slot < nf_aux_count; slot += 2u) {
        char name[16];
        uint32_t run_start, run_count;
        uint32_t blocks;
        uint64_t size;
        if (nf_aux_present[slot]) continue;
        if (!largest_free_run_nf(&s->volume, &run_start, &run_count, &s->error)) return false;
        (void)run_start;
        blocks = (uint32_t)((nf_aux_size[slot] + s->volume.fs_block_size - 1u) /
                            s->volume.fs_block_size);
        if (blocks > run_count) blocks = run_count;
        if (blocks == 0u) {
            snprintf(s->error.message, sizeof(s->error.message),
                     "no fragmented hole available for auxiliary slot %u", slot);
            return false;
        }
        size = (uint64_t)blocks * s->volume.fs_block_size -
               (1u + ((slot * 67u + 22u) %
                       (s->volume.fs_block_size - 1u)));
        aux_name_nf(slot, name);
        if (!create_file_full(&s->volume, name, size, nf_aux_seed[slot], 0u,
                              "libpfs3 fragmented refill", &s->error)) return false;
        nf_aux_size[slot] = size;
        nf_aux_present[slot] = true;
        printf("  reused  %-10s %10" PRIu64 " bytes (%" PRIu32 " blocks)\n",
               name, size, blocks);
    }
    return true;
}

static bool reuse_cycles_nf(struct test_state *s, uint64_t cycles)
{
    uint64_t i;
    for (i = 0u; i < cycles; ++i) {
        unsigned slot = (unsigned)(random_next(s) % SLOT_COUNT);
        char name[16], comment[32];
        uint32_t old_blocks = (uint32_t)((s->slots[slot].size + s->volume.fs_block_size - 1u) /
                                        s->volume.fs_block_size);
        uint32_t shrink = old_blocks > 64u ? (uint32_t)(random_next(s) % 64u) : 0u;
        uint32_t blocks = old_blocks > shrink ? old_blocks - shrink : 1u;
        uint64_t size = (uint64_t)blocks * s->volume.fs_block_size -
                        (1u + (random_next(s) % (s->volume.fs_block_size - 1u)));
        uint32_t seed = (uint32_t)random_next(s);

        slot_name(slot, false, name);
        slot_comment(slot, false, comment);
        if (!delete_file_full(&s->volume, name, &s->error) ||
            !create_file_full(&s->volume, name, size, seed, 0u, comment, &s->error)) return false;
        s->slots[slot].size = size;
        s->slots[slot].seed = seed;
        ++s->operation;

        if ((i + 1u) % 100u == 0u) {
            char phase[48];
            snprintf(phase, sizeof(phase), "reuse checkpoint %" PRIu64, i + 1u);
            if (!verify_slots(s) || !audit_nf(s, phase, false)) return false;
        }
    }
    return true;
}

static void usage_nf(void)
{
    puts("pfs3nearfull 0.7.0 - near-full/fragmentation reuse test\n\n"
         "Usage: pfs3nearfull /dev/shm/*libpfs3-test*.hdf [--raw] [--cycles N] [--seed N]\n\n"
         "Requires P5A00.DAT through P5A05.DAT from the completed 0.6/0.7 test.\n"
         "The image is modified in place. The original HDF is never accessed.");
}

int main(int argc, char **argv)
{
    struct test_state s;
    uint32_t initial_free, target_free, acceptable_free;
    uint64_t cycles = NF_REUSE_CYCLES;
    int i;

    memset(&s, 0, sizeof(s));
    s.random_state = UINT64_C(0x51f14a9d7732c60b);
    if (argc < 2) { usage_nf(); return 2; }
    s.path = argv[1];
    for (i = 2; i < argc; ++i) {
        if (!strcmp(argv[i], "--raw")) s.options.raw = true;
        else if (!strcmp(argv[i], "--cycles") && i + 1 < argc) cycles = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--seed") && i + 1 < argc) s.random_state = strtoull(argv[++i], NULL, 0);
        else { fprintf(stderr, "unknown option: %s\n", argv[i]); return 2; }
    }
    if (!full_safe_target(s.path, &s.error)) {
        fprintf(stderr, "SAFETY REFUSAL: %s\n", s.error.message); return 1;
    }
    if (!full_open(&s, true)) { fprintf(stderr, "open failed: %s\n", s.error.message); return 1; }
    if (!open_existing_slots_nf(&s) || !verify_slots(&s) || !audit_nf(&s, "baseline", true)) goto fail;
    if (!directory_growth_nf(&s)) goto fail;

    initial_free = s.volume.root.blocks_free;
    target_free = (uint32_t)(((uint64_t)initial_free * NF_TARGET_FREE_PERCENT) / 100u);
    if (target_free < 32u) target_free = 32u;
    if (target_free >= initial_free) target_free = initial_free / 2u;
    acceptable_free = initial_free / 8u;
    if (acceptable_free < target_free) acceptable_free = target_free;
    printf("Targeting approximately 95%% consumption of the initially free space: target free=%" PRIu32 " blocks\n", target_free);

    if (!fill_phase_nf(&s, target_free, acceptable_free) || !verify_slots(&s) || !audit_nf(&s, "95-percent fill", false)) goto fail;
    if (!delete_alternating_nf(&s) || !audit_nf(&s, "fragmented holes", false)) goto fail;
    if (!multi_extent_probe_nf(&s, target_free)) goto fail;
    if (!refill_deleted_nf(&s, target_free) || !verify_slots(&s) || !audit_nf(&s, "fragmented refill", false)) goto fail;
    if (!reuse_cycles_nf(&s, cycles) || !verify_slots(&s) || !audit_nf(&s, "final full audit", true)) goto fail;

    printf("\nNEAR-FULL TEST PASS: initial-free=%" PRIu32 " final-free=%" PRIu32
           " reuse-cycles=%" PRIu64 "\n", initial_free, s.volume.root.blocks_free, cycles);
    printf("The RAM image remains suitable for a final Amiberry open/copy/delete test.\n");
    pfs3_image_close(&s.image);
    return 0;
fail:
    fprintf(stderr, "NEAR-FULL TEST FAILED at op=%" PRIu64 ": %s\n", s.operation, s.error.message);
    pfs3_image_close(&s.image);
    return 1;
}
