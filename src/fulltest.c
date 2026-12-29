#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700

/*
 * Reuse the audited 0.4 real-volume primitives in the same translation unit.
 * Renaming its CLI entry point keeps the original compatibility tool intact.
 */
#define main pfs3compat_040_main
#include "compat.c"
#undef main

#include <limits.h>
#include <sys/statfs.h>

#define TMPFS_MAGIC 0x01021994L
#define SLOT_COUNT 6u
#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

struct raw_entry {
    uint32_t directory_block;
    size_t offset;
    size_t record_size;
    int8_t type;
    uint32_t anode;
    uint64_t size;
    uint8_t protection;
    size_t name_length;
    size_t comment_length;
};

struct slot_state {
    bool variant_b;
    uint64_t size;
    uint32_t seed;
    uint8_t protection;
    bool comment_b;
};

struct test_state {
    const char *path;
    struct pfs3_open_options options;
    struct pfs3_image image;
    struct pfs3_volume volume;
    struct pfs3_error error;
    FILE *journal;
    uint64_t operation;
    uint64_t mutations;
    uint64_t checkpoint;
    uint64_t random_state;
    struct slot_state slots[SLOT_COUNT];
};

static const uint64_t final_sizes[SLOT_COUNT] = {
    0u, 1u, 127u, 512u, 4096u, 65536u
};

static const uint64_t mutation_sizes[] = {
    0u, 1u, 7u, 127u, 511u, 512u, 513u, 4096u, 8193u, 32768u, 65536u
};

static void full_error(struct pfs3_error *error, const char *message)
{
    snprintf(error->message, sizeof(error->message), "%s", message);
}

static bool full_safe_target(const char *path, struct pfs3_error *error)
{
    struct stat st;
    struct statfs fs;
    char resolved[PATH_MAX];
    const char *base;

    if (lstat(path, &st) != 0) {
        snprintf(error->message, sizeof(error->message),
                 "cannot stat target: %s", strerror(errno));
        return false;
    }
    if (!S_ISREG(st.st_mode) || S_ISLNK(st.st_mode)) {
        full_error(error, "mutation target must be a regular non-symlink file");
        return false;
    }
    if (!realpath(path, resolved)) {
        snprintf(error->message, sizeof(error->message),
                 "cannot resolve target: %s", strerror(errno));
        return false;
    }
    if (strncmp(resolved, "/dev/shm/", 9u) != 0) {
        full_error(error, "write test refuses targets outside /dev/shm");
        return false;
    }
    base = strrchr(resolved, '/');
    base = base ? base + 1 : resolved;
    if (!strstr(base, "libpfs3-test")) {
        full_error(error, "write target name must contain 'libpfs3-test'");
        return false;
    }
    if (statfs(resolved, &fs) != 0 || (long)fs.f_type != TMPFS_MAGIC) {
        full_error(error, "write target is not on a tmpfs RAM filesystem");
        return false;
    }
    return true;
}

static bool full_open(struct test_state *state, bool writable)
{
    memset(&state->image, 0, sizeof(state->image));
    memset(&state->volume, 0, sizeof(state->volume));
    memset(&state->error, 0, sizeof(state->error));

    if (writable) {
        if (!pfs3_image_open_rw(&state->image, state->path, &state->error)) {
            return false;
        }
    } else if (!pfs3_image_open(&state->image, state->path, &state->error)) {
        return false;
    }

    if (!pfs3_volume_open(&state->volume, &state->image,
                          &state->options, &state->error)) {
        pfs3_image_close(&state->image);
        return false;
    }
    if (writable && !legacy_write_profile_supported(&state->volume,
                                                     &state->error)) {
        pfs3_image_close(&state->image);
        return false;
    }
    return true;
}

static bool full_reopen(struct test_state *state)
{
    if (!sync_image(&state->image)) {
        snprintf(state->error.message, sizeof(state->error.message),
                 "sync failed: %s", strerror(errno));
        return false;
    }
    pfs3_image_close(&state->image);
    return full_open(state, true);
}

static bool parse_raw_entry(struct pfs3_volume *volume, const uint8_t *block,
                            size_t offset, struct raw_entry *entry,
                            struct pfs3_error *error)
{
    uint8_t record_size;
    size_t name_length;
    size_t comment_offset;
    size_t comment_length = 0u;

    if (offset >= volume->reserved_block_size || block[offset] == 0u) {
        full_error(error, "directory entry is absent");
        return false;
    }
    record_size = block[offset];
    if (record_size < 20u ||
        offset + record_size > volume->reserved_block_size) {
        full_error(error, "malformed directory entry");
        return false;
    }
    name_length = block[offset + 17u];
    if (name_length > PFS3_MAX_NAME ||
        18u + name_length > record_size) {
        full_error(error, "malformed directory filename length");
        return false;
    }
    comment_offset = offset + 18u + name_length;
    if (comment_offset < offset + record_size) {
        comment_length = block[comment_offset];
        if (comment_offset + 1u + comment_length >
            offset + record_size) {
            full_error(error, "malformed directory comment length");
            return false;
        }
    }

    memset(entry, 0, sizeof(*entry));
    entry->offset = offset;
    entry->record_size = record_size;
    entry->type = (int8_t)block[offset + 1u];
    entry->anode = rd32(block + offset + 2u);
    entry->size = rd32(block + offset + 6u);
    entry->protection = block[offset + 16u];
    entry->name_length = name_length;
    entry->comment_length = comment_length;
    return true;
}

static bool find_root_entry(struct pfs3_volume *volume, const char *name,
                            struct raw_entry *entry, bool *found,
                            struct pfs3_error *error)
{
    uint32_t current = PFS3_ANODE_ROOTDIR;
    uint32_t steps = 0u;
    uint8_t *block = malloc(volume->reserved_block_size);

    if (!block) {
        full_error(error, "out of memory searching root directory");
        return false;
    }
    *found = false;

    while (current != 0u) {
        uint32_t count, block_number, next;
        uint32_t block_offset;

        if (++steps > MAX_CHAIN ||
            !get_anode(volume, current, &count, &block_number, &next, error)) {
            free(block);
            return false;
        }

        for (block_offset = 0u; block_offset < count; ++block_offset) {
            uint32_t directory_block = block_number + block_offset;
            size_t position = 20u;

            if (!res_io(volume, directory_block, block, false, error) ||
                rd16(block) != ID_DBLK) {
                free(block);
                if (!error->message[0]) {
                    full_error(error, "invalid root directory block");
                }
                return false;
            }

            while (position < volume->reserved_block_size &&
                   block[position] != 0u) {
                struct raw_entry candidate;
                char candidate_name[PFS3_MAX_NAME + 1u];

                if (!parse_raw_entry(volume, block, position,
                                     &candidate, error)) {
                    free(block);
                    return false;
                }
                memcpy(candidate_name, block + position + 18u,
                       candidate.name_length);
                candidate_name[candidate.name_length] = '\0';

                if (strcasecmp(candidate_name, name) == 0) {
                    candidate.directory_block = directory_block;
                    *entry = candidate;
                    *found = true;
                    free(block);
                    return true;
                }
                position += candidate.record_size;
            }
        }
        current = next;
    }

    free(block);
    return true;
}

static bool clear_anode(struct pfs3_volume *volume, uint32_t anode,
                        struct pfs3_error *error)
{
    return set_anode(volume, anode, 0u, 0u, 0u, error);
}

static bool free_run_full(struct pfs3_volume *volume, uint32_t start,
                          uint32_t count, struct pfs3_error *error)
{
    uint32_t index;
    for (index = 0u; index < count; ++index) {
        if (!bitmap_set(volume, start + index, true, error)) {
            return false;
        }
    }
    return true;
}

static bool update_entry_size(struct pfs3_volume *volume,
                              const struct raw_entry *entry,
                              uint64_t size,
                              struct pfs3_error *error)
{
    uint8_t *block = malloc(volume->reserved_block_size);
    uint16_t day, minute, tick;
    bool ok;

    if (!block) {
        full_error(error, "out of memory updating directory entry");
        return false;
    }
    if (!res_io(volume, entry->directory_block, block, false, error) ||
        rd16(block) != ID_DBLK ||
        block[entry->offset] != entry->record_size) {
        free(block);
        if (!error->message[0]) {
            full_error(error, "directory entry changed unexpectedly");
        }
        return false;
    }

    wr32(block + entry->offset + 6u, (uint32_t)size);
    amiga_now(&day, &minute, &tick);
    wr16(block + entry->offset + 10u, day);
    wr16(block + entry->offset + 12u, minute);
    wr16(block + entry->offset + 14u, tick);
    wr32(block + 4u, volume->root.datestamp + 1u);
    ok = res_io(volume, entry->directory_block, block, true, error);
    free(block);
    return ok;
}

static bool rename_entry(struct pfs3_volume *volume,
                         const char *old_name, const char *new_name,
                         struct pfs3_error *error)
{
    struct raw_entry old_entry, new_entry;
    bool old_found, new_found;
    uint8_t *block;
    bool ok;

    if (strlen(old_name) != strlen(new_name)) {
        full_error(error, "test rename requires equal-length names");
        return false;
    }
    if (!find_root_entry(volume, old_name, &old_entry,
                         &old_found, error) || !old_found) {
        if (!error->message[0]) full_error(error, "source test entry not found");
        return false;
    }
    if (!find_root_entry(volume, new_name, &new_entry,
                         &new_found, error)) {
        return false;
    }
    if (new_found) {
        full_error(error, "destination test name already exists");
        return false;
    }

    block = malloc(volume->reserved_block_size);
    if (!block) {
        full_error(error, "out of memory renaming test entry");
        return false;
    }
    if (!res_io(volume, old_entry.directory_block, block, false, error) ||
        rd16(block) != ID_DBLK ||
        block[old_entry.offset] != old_entry.record_size) {
        free(block);
        if (!error->message[0]) {
            full_error(error, "directory entry changed unexpectedly");
        }
        return false;
    }

    memcpy(block + old_entry.offset + 18u,
           new_name, old_entry.name_length);
    wr32(block + 4u, volume->root.datestamp + 1u);
    ok = res_io(volume, old_entry.directory_block, block, true, error);
    free(block);
    return ok;
}

static bool update_metadata(struct pfs3_volume *volume, const char *name,
                            uint8_t protection, const char *comment,
                            struct pfs3_error *error)
{
    struct raw_entry entry;
    bool found;
    size_t comment_length = strlen(comment);
    size_t comment_offset;
    uint8_t *block;
    uint16_t day, minute, tick;
    bool ok;

    if (!find_root_entry(volume, name, &entry, &found, error) || !found) {
        if (!error->message[0]) full_error(error, "test entry not found");
        return false;
    }
    if (comment_length != entry.comment_length) {
        full_error(error, "metadata update requires equal-length comment");
        return false;
    }

    block = malloc(volume->reserved_block_size);
    if (!block) {
        full_error(error, "out of memory updating metadata");
        return false;
    }
    if (!res_io(volume, entry.directory_block, block, false, error) ||
        rd16(block) != ID_DBLK ||
        block[entry.offset] != entry.record_size) {
        free(block);
        if (!error->message[0]) {
            full_error(error, "directory entry changed unexpectedly");
        }
        return false;
    }

    comment_offset = entry.offset + 18u + entry.name_length;
    block[entry.offset + 16u] = protection;
    memcpy(block + comment_offset + 1u, comment, comment_length);
    amiga_now(&day, &minute, &tick);
    wr16(block + entry.offset + 10u, day);
    wr16(block + entry.offset + 12u, minute);
    wr16(block + entry.offset + 14u, tick);
    wr32(block + 4u, volume->root.datestamp + 1u);

    ok = res_io(volume, entry.directory_block, block, true, error);
    free(block);
    return ok;
}

static bool remove_entry(struct pfs3_volume *volume,
                         const struct raw_entry *entry,
                         struct pfs3_error *error)
{
    uint8_t *block = malloc(volume->reserved_block_size);
    size_t source;
    size_t move_length;
    bool ok;

    if (!block) {
        full_error(error, "out of memory deleting directory entry");
        return false;
    }
    if (!res_io(volume, entry->directory_block, block, false, error) ||
        rd16(block) != ID_DBLK ||
        block[entry->offset] != entry->record_size) {
        free(block);
        if (!error->message[0]) {
            full_error(error, "directory entry changed unexpectedly");
        }
        return false;
    }

    source = entry->offset + entry->record_size;
    move_length = volume->reserved_block_size - source;
    memmove(block + entry->offset, block + source, move_length);
    memset(block + volume->reserved_block_size - entry->record_size,
           0, entry->record_size);
    wr32(block + 4u, volume->root.datestamp + 1u);

    ok = res_io(volume, entry->directory_block, block, true, error);
    free(block);
    return ok;
}

static bool write_pattern_extent(struct pfs3_volume *volume,
                                 uint32_t start, uint64_t size,
                                 uint32_t seed,
                                 struct pfs3_error *error)
{
    uint32_t blocks = (uint32_t)((size + volume->fs_block_size - 1u) /
                                 volume->fs_block_size);
    uint8_t *all = malloc(size ? (size_t)size : 1u);
    uint8_t *block = calloc(volume->fs_block_size, 1u);
    uint32_t index;

    if (!all || !block) {
        free(all);
        free(block);
        full_error(error, "out of memory writing test pattern");
        return false;
    }
    fill_pattern(all, (size_t)size, seed);

    for (index = 0u; index < blocks; ++index) {
        size_t offset = (size_t)index * volume->fs_block_size;
        size_t remaining = (size_t)size - offset;
        size_t take = remaining < volume->fs_block_size
                    ? remaining : volume->fs_block_size;
        memset(block, 0, volume->fs_block_size);
        memcpy(block, all + offset, take);
        if (!fs_io(volume, start + index, block, true, error)) {
            free(all);
            free(block);
            return false;
        }
    }

    free(all);
    free(block);
    return true;
}

static bool create_file_full(struct pfs3_volume *volume, const char *name,
                             uint64_t size, uint32_t seed,
                             uint8_t protection, const char *comment,
                             struct pfs3_error *error)
{
    struct raw_entry entry;
    bool found;
    uint32_t anode = 0u;
    uint32_t blocks;
    uint32_t start = 0xffffffffu;
    uint64_t ignored_hash;

    if (size > UINT32_MAX || size > SIZE_MAX) {
        full_error(error, "test file size is unsupported");
        return false;
    }
    if (!find_root_entry(volume, name, &entry, &found, error)) {
        return false;
    }
    if (found) {
        full_error(error, "test filename already exists");
        return false;
    }

    /*
     * Keep creation on the exact 0.4 path, which already passed the
     * Linux -> Amiga -> Linux interoperability round trip.
     */
    if (!write_created_file(volume, name, (size_t)size, seed,
                            protection, comment, &ignored_hash, error)) {
        return false;
    }
    (void)anode;
    (void)blocks;
    (void)start;
    return true;
}

static bool rewrite_file_full(struct pfs3_volume *volume, const char *name,
                              uint64_t size, uint32_t seed,
                              struct pfs3_error *error)
{
    struct raw_entry entry;
    bool found;
    uint32_t new_blocks;
    int64_t delta;
    struct real_chain old_chain = {0};
    struct real_chain new_chain = {0};
    bool new_committed = false;

    if (size > UINT32_MAX || size > SIZE_MAX) {
        full_error(error, "test file size is unsupported");
        return false;
    }
    if (!find_root_entry(volume, name, &entry, &found, error) || !found) {
        if (!error->message[0]) full_error(error, "test file to rewrite not found");
        return false;
    }
    if (entry.type != ST_FILE || !load_chain(volume, entry.anode, &old_chain, error)) {
        return false;
    }

    new_blocks = (uint32_t)((size + volume->fs_block_size - 1u) /
                            volume->fs_block_size);
    if (!allocate_fragmented_chain(volume, entry.anode, new_blocks,
                                   &new_chain, error) ||
        !write_pattern_chain(volume, &new_chain, size, seed, error) ||
        !commit_chain(volume, &new_chain, error)) {
        goto fail;
    }
    new_committed = true;
    if (!update_entry_size(volume, &entry, size, error)) goto fail;

    if (!release_chain_allocation(volume, &old_chain, false, false, error)) {
        chain_reset(&old_chain);
        chain_reset(&new_chain);
        return false;
    }
    delta = (int64_t)old_chain.total_blocks - (int64_t)new_chain.total_blocks;
    if (delta != 0 && !update_root_counts(volume, delta, error)) {
        chain_reset(&old_chain);
        chain_reset(&new_chain);
        return false;
    }
    chain_reset(&old_chain);
    chain_reset(&new_chain);
    return true;

fail:
    {
        struct pfs3_error ignored = {{0}};
        if (new_committed) (void)commit_chain(volume, &old_chain, &ignored);
        (void)release_chain_allocation(volume, &new_chain, false, false, &ignored);
    }
    chain_reset(&old_chain);
    chain_reset(&new_chain);
    return false;
}

static bool delete_file_full(struct pfs3_volume *volume, const char *name,
                             struct pfs3_error *error)
{
    struct raw_entry entry;
    bool found;
    struct real_chain chain = {0};

    if (!find_root_entry(volume, name, &entry, &found, error) || !found) {
        if (!error->message[0]) full_error(error, "test file to delete not found");
        return false;
    }
    if (entry.type != ST_FILE || !load_chain(volume, entry.anode, &chain, error)) {
        return false;
    }
    if (!remove_entry(volume, &entry, error) ||
        !prune_empty_root_dirblock(volume, entry.directory_block, error) ||
        !release_chain_allocation(volume, &chain, true, true, error)) {
        chain_reset(&chain);
        return false;
    }
    chain_reset(&chain);
    return true;
}

static void slot_name(unsigned slot, bool variant_b, char output[16])
{
    snprintf(output, 16u, "P5%c%02u.DAT",
             variant_b ? 'B' : 'A', slot);
}

static void slot_comment(unsigned slot, bool variant_b, char output[32])
{
    snprintf(output, 32u, "libpfs3 slot %02u state %c",
             slot, variant_b ? 'B' : 'A');
}

static bool verify_slot(struct pfs3_volume *volume, unsigned slot,
                        const struct slot_state *state,
                        struct pfs3_error *error)
{
    char name[16];
    uint64_t expected_hash;
    uint8_t *expected;

    slot_name(slot, state->variant_b, name);
    expected = malloc(state->size ? (size_t)state->size : 1u);
    if (!expected) {
        full_error(error, "out of memory verifying test slot");
        return false;
    }
    fill_pattern(expected, (size_t)state->size, state->seed);
    expected_hash = hash64(expected, (size_t)state->size);
    free(expected);

    return verify_content(volume, name, (size_t)state->size,
                          state->seed, expected_hash, error);
}

struct test_extent {
    uint32_t start;
    uint32_t count;
};

static bool verify_slots(struct test_state *state)
{
    struct test_extent *extents = NULL;
    size_t extent_count = 0u, extent_capacity = 0u;
    unsigned slot;

    for (slot = 0u; slot < SLOT_COUNT; ++slot) {
        char name[16];
        struct raw_entry entry;
        bool found;
        uint32_t expected_blocks;
        struct real_chain chain = {0};
        size_t item;

        if (!verify_slot(&state->volume, slot,
                         &state->slots[slot], &state->error)) goto fail;
        slot_name(slot, state->slots[slot].variant_b, name);
        if (!find_root_entry(&state->volume, name,
                             &entry, &found, &state->error) || !found ||
            !load_chain(&state->volume, entry.anode, &chain, &state->error)) {
            if (!state->error.message[0]) {
                full_error(&state->error, "cannot resolve generated test chain");
            }
            chain_reset(&chain);
            goto fail;
        }
        expected_blocks = (uint32_t)((state->slots[slot].size +
                           state->volume.fs_block_size - 1u) /
                           state->volume.fs_block_size);
        if (chain.total_blocks != expected_blocks ||
            (expected_blocks == 0u &&
             (chain.count != 1u || chain.items[0].start != 0xffffffffu))) {
            full_error(&state->error, "generated test anode geometry mismatch");
            chain_reset(&chain);
            goto fail;
        }
        for (item = 0u; item < chain.count; ++item) {
            uint32_t offset;
            if (chain.items[item].count == 0u) continue;
            if (extent_count == extent_capacity) {
                size_t next_capacity = extent_capacity ? extent_capacity * 2u : 32u;
                struct test_extent *next = realloc(extents,
                    next_capacity * sizeof(*extents));
                if (!next) {
                    full_error(&state->error, "out of memory auditing test extents");
                    chain_reset(&chain);
                    goto fail;
                }
                extents = next;
                extent_capacity = next_capacity;
            }
            extents[extent_count].start = chain.items[item].start;
            extents[extent_count].count = chain.items[item].count;
            ++extent_count;
            for (offset = 0u; offset < chain.items[item].count; ++offset) {
                bool is_free;
                if (!bitmap_is_free(&state->volume,
                                    chain.items[item].start + offset,
                                    &is_free, &state->error)) {
                    chain_reset(&chain);
                    goto fail;
                }
                if (is_free) {
                    snprintf(state->error.message,
                             sizeof(state->error.message),
                             "%s live data block %" PRIu32 " is marked free",
                             name, chain.items[item].start + offset);
                    chain_reset(&chain);
                    goto fail;
                }
            }
        }
        chain_reset(&chain);
    }

    for (size_t i = 0u; i < extent_count; ++i) {
        uint64_t end_i = (uint64_t)extents[i].start + extents[i].count;
        for (size_t j = i + 1u; j < extent_count; ++j) {
            uint64_t end_j = (uint64_t)extents[j].start + extents[j].count;
            if ((uint64_t)extents[i].start < end_j &&
                (uint64_t)extents[j].start < end_i) {
                full_error(&state->error, "generated test data extents overlap");
                goto fail;
            }
        }
    }
    free(extents);
    return true;

fail:
    free(extents);
    return false;
}

static bool bitmap_count_and_live_check(struct pfs3_volume *volume,
                                        struct pfs3_error *error)
{
    uint32_t data_start = volume->root.last_reserved + 1u;
    uint64_t data_blocks = (uint64_t)volume->root.disksize_blocks - data_start;
    uint32_t longs_per_bitmap =
        (volume->reserved_block_size - 12u) / 4u;
    uint64_t bits_per_bitmap = (uint64_t)longs_per_bitmap * 32u;
    uint64_t bitmap_count =
        (data_blocks + bits_per_bitmap - 1u) / bits_per_bitmap;
    uint64_t free_count = 0u;
    uint64_t sequence;
    uint8_t *buffer = malloc(volume->reserved_block_size);

    if (!buffer) {
        full_error(error, "out of memory auditing allocation bitmap");
        return false;
    }

    for (sequence = 0u; sequence < bitmap_count; ++sequence) {
        uint32_t bitmap_block;
        uint64_t first = sequence * bits_per_bitmap;
        uint64_t remaining = data_blocks - first;
        uint64_t bits_here =
            remaining < bits_per_bitmap ? remaining : bits_per_bitmap;
        uint64_t bit;

        if (sequence > UINT32_MAX ||
            !bitmap_block_location(volume, (uint32_t)sequence,
                                   &bitmap_block, error) ||
            !res_io(volume, bitmap_block, buffer, false, error) ||
            rd16(buffer) != ID_BMBLK) {
            free(buffer);
            if (!error->message[0]) {
                full_error(error, "invalid bitmap during audit");
            }
            return false;
        }

        for (bit = 0u; bit < bits_here; ++bit) {
            uint32_t word =
                rd32(buffer + 12u + (size_t)(bit / 32u) * 4u);
            if ((word & (0x80000000u >> (bit % 32u))) != 0u) {
                ++free_count;
            }
        }
    }

    free(buffer);
    if (free_count != volume->root.blocks_free) {
        snprintf(error->message, sizeof(error->message),
                 "bitmap free count=%" PRIu64
                 " root blocks_free=%" PRIu32,
                 free_count, volume->root.blocks_free);
        return false;
    }
    return true;
}


struct lite_context {
    struct pfs3_volume *volume;
    struct pfs3_error *error;
    uint32_t *seen_directories;
    size_t seen_count;
    size_t seen_capacity;
    uint64_t files;
    uint64_t dirs;
    uint64_t bytes;
    unsigned depth;
    bool failed;
};

static bool lite_seen(const struct lite_context *context, uint32_t anode)
{
    size_t index;
    for (index = 0u; index < context->seen_count; ++index) {
        if (context->seen_directories[index] == anode) return true;
    }
    return false;
}

static bool lite_add(struct lite_context *context, uint32_t anode)
{
    if (context->seen_count == context->seen_capacity) {
        size_t capacity = context->seen_capacity
                        ? context->seen_capacity * 2u : 64u;
        uint32_t *items = realloc(context->seen_directories,
                                  capacity * sizeof(*items));
        if (!items) {
            full_error(context->error,
                       "out of memory tracking directory traversal");
            return false;
        }
        context->seen_directories = items;
        context->seen_capacity = capacity;
    }
    context->seen_directories[context->seen_count++] = anode;
    return true;
}

static int lite_callback(const struct pfs3_dir_entry *entry, void *userdata)
{
    struct lite_context *context = userdata;

    if (context->failed) return -1;
    if (pfs3_type_is_directory(entry->type)) {
        if (lite_seen(context, entry->anode)) {
            if (entry->type == 4) return 0;
            full_error(context->error,
                       "duplicate/cyclic normal directory anode");
            context->failed = true;
            return -1;
        }
        if (context->depth >= 256u ||
            !lite_add(context, entry->anode)) {
            if (!context->error->message[0]) {
                full_error(context->error,
                           "directory traversal depth exceeded");
            }
            context->failed = true;
            return -1;
        }
        ++context->dirs;
        ++context->depth;
        if (!pfs3_list_directory(context->volume, entry->anode,
                                 lite_callback, context,
                                 context->error)) {
            --context->depth;
            context->failed = true;
            return -1;
        }
        --context->depth;
    } else if (pfs3_type_is_file(entry->type)) {
        ++context->files;
        context->bytes += entry->size;
    }
    return 0;
}

static bool lightweight_traversal(struct pfs3_volume *volume,
                                  struct pfs3_error *error,
                                  struct verify_ctx *summary)
{
    struct lite_context context;
    bool ok;

    memset(&context, 0, sizeof(context));
    context.volume = volume;
    context.error = error;
    if (!lite_add(&context, PFS3_ANODE_ROOTDIR)) return false;
    ok = pfs3_list_directory(volume, PFS3_ANODE_ROOTDIR,
                             lite_callback, &context, error) &&
         !context.failed;
    if (ok && summary) {
        memset(summary, 0, sizeof(*summary));
        summary->v = volume;
        summary->e = error;
        summary->files = context.files;
        summary->dirs = context.dirs;
        summary->bytes = context.bytes;
    }
    free(context.seen_directories);
    return ok;
}

static bool full_audit(struct pfs3_volume *volume, bool read_contents,
                       struct pfs3_error *error,
                       struct verify_ctx *summary)
{
    struct verify_ctx context;

    memset(&context, 0, sizeof(context));
    if (read_contents) {
        if (!traversal_verify(volume, error, &context)) {
            return false;
        }
    } else if (!lightweight_traversal(volume, error, &context)) {
        /* Generated files are read byte-for-byte separately at checkpoints. */
        return false;
    }
    if (!bitmap_count_and_live_check(volume, error)) {
        return false;
    }
    if (summary) *summary = context;
    return true;
}

static uint64_t random_next(struct test_state *state)
{
    uint64_t value = state->random_state;
    value ^= value >> 12;
    value ^= value << 25;
    value ^= value >> 27;
    state->random_state = value;
    return value * UINT64_C(2685821657736338717);
}

static void journal(struct test_state *state, const char *action,
                    unsigned slot, const char *details)
{
    if (!state->journal) return;
    fprintf(state->journal, "%010" PRIu64 " %-10s slot=%u %s\n",
            state->operation, action, slot,
            details ? details : "");
    fflush(state->journal);
}

static bool namespace_is_clear(struct test_state *state)
{
    unsigned slot;

    for (slot = 0u; slot < SLOT_COUNT; ++slot) {
        unsigned variant;
        for (variant = 0u; variant < 2u; ++variant) {
            char name[16];
            struct raw_entry entry;
            bool found;
            slot_name(slot, variant != 0u, name);
            if (!find_root_entry(&state->volume, name,
                                 &entry, &found, &state->error)) {
                return false;
            }
            if (found) {
                snprintf(state->error.message,
                         sizeof(state->error.message),
                         "test namespace entry %s already exists", name);
                return false;
            }
        }
    }
    return true;
}

static bool create_initial_set(struct test_state *state)
{
    unsigned slot;

    for (slot = 0u; slot < SLOT_COUNT; ++slot) {
        char name[16];
        char comment[32];
        struct slot_state *item = &state->slots[slot];

        item->variant_b = false;
        item->size = final_sizes[slot];
        item->seed = UINT32_C(0x50000000) + slot;
        item->protection = 0u;
        item->comment_b = false;

        slot_name(slot, false, name);
        slot_comment(slot, false, comment);
        if (!create_file_full(&state->volume, name, item->size,
                              item->seed, item->protection,
                              comment, &state->error)) {
            return false;
        }
        ++state->operation;
        journal(state, "CREATE", slot, name);
    }
    return true;
}

static bool mutate_once(struct test_state *state)
{
    unsigned slot = (unsigned)(random_next(state) % SLOT_COUNT);
    unsigned action = (unsigned)(random_next(state) % 6u);
    struct slot_state *item = &state->slots[slot];
    char name[16];
    char detail[160];

    slot_name(slot, item->variant_b, name);
    ++state->operation;

    switch (action) {
        case 0: {
            uint64_t new_size =
                mutation_sizes[random_next(state) %
                               ARRAY_LEN(mutation_sizes)];
            uint32_t new_seed = (uint32_t)random_next(state);
            snprintf(detail, sizeof(detail),
                     "%s old=%" PRIu64 " new=%" PRIu64
                     " seed=%08" PRIx32,
                     name, item->size, new_size, new_seed);
            journal(state, "REWRITE", slot, detail);
            if (!rewrite_file_full(&state->volume, name,
                                   new_size, new_seed,
                                   &state->error)) {
                return false;
            }
            item->size = new_size;
            item->seed = new_seed;
            return true;
        }
        case 1: {
            char new_name[16];
            slot_name(slot, !item->variant_b, new_name);
            snprintf(detail, sizeof(detail), "%s -> %s",
                     name, new_name);
            journal(state, "RENAME", slot, detail);
            if (!rename_entry(&state->volume, name,
                              new_name, &state->error)) {
                return false;
            }
            item->variant_b = !item->variant_b;
            return true;
        }
        case 2: {
            char comment[32];
            item->protection ^= 0x0fu;
            item->comment_b = !item->comment_b;
            slot_comment(slot, item->comment_b, comment);
            snprintf(detail, sizeof(detail),
                     "%s protect=%02x comment=%c",
                     name, item->protection,
                     item->comment_b ? 'B' : 'A');
            journal(state, "METADATA", slot, detail);
            return update_metadata(&state->volume, name,
                                   item->protection, comment,
                                   &state->error);
        }
        case 3: {
            uint64_t new_size =
                mutation_sizes[random_next(state) %
                               ARRAY_LEN(mutation_sizes)];
            uint32_t new_seed = (uint32_t)random_next(state);
            char comment[32];
            slot_comment(slot, item->comment_b, comment);
            snprintf(detail, sizeof(detail),
                     "%s size=%" PRIu64 " seed=%08" PRIx32,
                     name, new_size, new_seed);
            journal(state, "RECYCLE", slot, detail);
            if (!delete_file_full(&state->volume, name,
                                  &state->error) ||
                !create_file_full(&state->volume, name,
                                  new_size, new_seed,
                                  item->protection, comment,
                                  &state->error)) {
                return false;
            }
            item->size = new_size;
            item->seed = new_seed;
            return true;
        }
        case 4:
            snprintf(detail, sizeof(detail),
                     "%s size=%" PRIu64, name, item->size);
            journal(state, "READBACK", slot, detail);
            return verify_slot(&state->volume, slot,
                               item, &state->error);
        default: {
            uint64_t grow = 1u + (random_next(state) % 8192u);
            uint64_t new_size = item->size + grow;
            uint32_t new_seed =
                item->seed ^ (uint32_t)random_next(state);
            if (new_size > 65536u) new_size %= 65537u;
            snprintf(detail, sizeof(detail),
                     "%s old=%" PRIu64 " new=%" PRIu64,
                     name, item->size, new_size);
            journal(state, "GROW", slot, detail);
            if (!rewrite_file_full(&state->volume, name,
                                   new_size, new_seed,
                                   &state->error)) {
                return false;
            }
            item->size = new_size;
            item->seed = new_seed;
            return true;
        }
    }
}

static bool checkpoint_test(struct test_state *state, bool final)
{
    struct verify_ctx summary;

    if (!sync_image(&state->image)) {
        snprintf(state->error.message, sizeof(state->error.message),
                 "sync failed: %s", strerror(errno));
        return false;
    }
    if (!verify_slots(state) ||
        !full_audit(&state->volume, final,
                    &state->error, &summary)) {
        return false;
    }

    printf("PASS checkpoint op=%" PRIu64
           " files=%" PRIu64 " dirs=%" PRIu64
           " bytes=%" PRIu64 " free=%" PRIu32 "\n",
           state->operation, summary.files, summary.dirs,
           summary.bytes, state->volume.root.blocks_free);

    if (!full_reopen(state)) return false;
    return verify_slots(state);
}

static bool normalize_set(struct test_state *state)
{
    unsigned slot;

    for (slot = 0u; slot < SLOT_COUNT; ++slot) {
        struct slot_state *item = &state->slots[slot];
        char current_name[16];
        char final_name[16];
        char comment[32];

        slot_name(slot, item->variant_b, current_name);
        slot_name(slot, false, final_name);

        if (item->variant_b) {
            ++state->operation;
            journal(state, "FINALNAME", slot, final_name);
            if (!rename_entry(&state->volume, current_name,
                              final_name, &state->error)) {
                return false;
            }
            item->variant_b = false;
        }

        item->size = final_sizes[slot];
        item->seed = UINT32_C(0x5f000000) + slot;
        item->protection = 0u;
        item->comment_b = false;

        ++state->operation;
        journal(state, "FINALDATA", slot, final_name);
        if (!rewrite_file_full(&state->volume, final_name,
                               item->size, item->seed,
                               &state->error)) {
            return false;
        }
        slot_comment(slot, false, comment);
        if (!update_metadata(&state->volume, final_name,
                             0u, comment, &state->error)) {
            return false;
        }
    }
    return true;
}

#ifndef PFS3_FULLTEST_NO_MAIN
static void full_usage(void)
{
    puts(
        "pfs3fulltest 0.7.0 - aggressive copied-volume test\n"
        "\n"
        "Usage:\n"
        "  pfs3fulltest IMAGE [options]\n"
        "\n"
        "Options:\n"
        "  --operations N       mixed mutation count (default 10000)\n"
        "  --checkpoint N       verify/reopen interval (default 250)\n"
        "  --seed N             reproducible 64-bit seed\n"
        "  --journal PATH       transaction journal\n"
        "  --verify-only        read-only traversal and bitmap audit\n"
        "  --raw                raw PFS3 partition image\n"
        "  --partition N        RDB partition number\n"
        "  --partition-name X   RDB partition name\n"
        "\n"
        "Mutation mode only accepts a regular file on /dev/shm tmpfs whose\n"
        "filename contains 'libpfs3-test'. Use run-work-hdf-test.sh.\n"
    );
}

int main(int argc, char **argv)
{
    struct test_state state;
    const char *journal_path = "pfs3-fulltest-journal.log";
    bool verify_only = false;
    int index;

    memset(&state, 0, sizeof(state));
    state.mutations = 10000u;
    state.checkpoint = 250u;
    state.random_state = UINT64_C(0x50f53a7d1b9c2468);

    if (argc < 2) {
        full_usage();
        return 2;
    }
    state.path = argv[1];

    for (index = 2; index < argc; ++index) {
        if (!strcmp(argv[index], "--operations") &&
            index + 1 < argc) {
            state.mutations = strtoull(argv[++index], NULL, 0);
        } else if (!strcmp(argv[index], "--checkpoint") &&
                   index + 1 < argc) {
            state.checkpoint = strtoull(argv[++index], NULL, 0);
        } else if (!strcmp(argv[index], "--seed") &&
                   index + 1 < argc) {
            state.random_state = strtoull(argv[++index], NULL, 0);
        } else if (!strcmp(argv[index], "--journal") &&
                   index + 1 < argc) {
            journal_path = argv[++index];
        } else if (!strcmp(argv[index], "--verify-only")) {
            verify_only = true;
        } else if (!strcmp(argv[index], "--raw")) {
            state.options.raw = true;
        } else if (!strcmp(argv[index], "--partition") &&
                   index + 1 < argc) {
            state.options.partition_set = true;
            state.options.partition_index =
                (unsigned)strtoul(argv[++index], NULL, 0);
        } else if (!strcmp(argv[index], "--partition-name") &&
                   index + 1 < argc) {
            state.options.partition_name_set = true;
            snprintf(state.options.partition_name,
                     sizeof(state.options.partition_name),
                     "%s", argv[++index]);
        } else if (!strcmp(argv[index], "--help")) {
            full_usage();
            return 0;
        } else {
            fprintf(stderr, "unknown/incomplete option: %s\n",
                    argv[index]);
            return 2;
        }
    }
    if (state.checkpoint == 0u) state.checkpoint = 250u;

    if (verify_only) {
        struct verify_ctx summary;
        if (!full_open(&state, false)) {
            fprintf(stderr, "open failed: %s\n",
                    state.error.message);
            return 1;
        }
        if (!full_audit(&state.volume, true,
                        &state.error, &summary)) {
            fprintf(stderr, "VERIFY FAILED: %s\n",
                    state.error.message);
            pfs3_image_close(&state.image);
            return 1;
        }
        printf("VERIFY PASS: files=%" PRIu64
               " dirs=%" PRIu64 " bytes=%" PRIu64
               " bitmap-free=%" PRIu32 "\n",
               summary.files, summary.dirs, summary.bytes,
               state.volume.root.blocks_free);
        pfs3_image_close(&state.image);
        return 0;
    }

    if (!full_safe_target(state.path, &state.error)) {
        fprintf(stderr, "SAFETY REFUSAL: %s\n",
                state.error.message);
        return 1;
    }

    state.journal = fopen(journal_path, "w");
    if (!state.journal) {
        fprintf(stderr, "cannot create journal %s: %s\n",
                journal_path, strerror(errno));
        return 1;
    }
    fprintf(state.journal,
            "# pfs3fulltest 0.7.0 image=%s mutations=%" PRIu64
            " checkpoint=%" PRIu64 " seed=%016" PRIx64 "\n",
            state.path, state.mutations, state.checkpoint,
            state.random_state);
    fflush(state.journal);

    if (!full_open(&state, true)) {
        fprintf(stderr, "open failed: %s\n",
                state.error.message);
        fclose(state.journal);
        return 1;
    }

    {
        struct verify_ctx baseline;
        if (!full_audit(&state.volume, true,
                        &state.error, &baseline)) {
            fprintf(stderr, "BASELINE FAILED: %s\n",
                    state.error.message);
            pfs3_image_close(&state.image);
            fclose(state.journal);
            return 1;
        }
        printf("PASS baseline: files=%" PRIu64
               " dirs=%" PRIu64 " bytes=%" PRIu64
               " free=%" PRIu32 "\n",
               baseline.files, baseline.dirs, baseline.bytes,
               state.volume.root.blocks_free);
    }

    if (!namespace_is_clear(&state) ||
        !create_initial_set(&state) ||
        !checkpoint_test(&state, false)) {
        fprintf(stderr,
                "INITIAL SET FAILED at op=%" PRIu64 ": %s\n",
                state.operation, state.error.message);
        pfs3_image_close(&state.image);
        fclose(state.journal);
        return 1;
    }

    while (state.operation < state.mutations + SLOT_COUNT) {
        if (!mutate_once(&state)) {
            fprintf(stderr,
                    "MUTATION FAILED at op=%" PRIu64 ": %s\n",
                    state.operation, state.error.message);
            fprintf(stderr, "Exact sequence: %s\n", journal_path);
            pfs3_image_close(&state.image);
            fclose(state.journal);
            return 1;
        }
        if ((state.operation - SLOT_COUNT) % state.checkpoint == 0u &&
            !checkpoint_test(&state, false)) {
            fprintf(stderr,
                    "CHECKPOINT FAILED at op=%" PRIu64 ": %s\n",
                    state.operation, state.error.message);
            pfs3_image_close(&state.image);
            fclose(state.journal);
            return 1;
        }
    }

    if (!normalize_set(&state) ||
        !checkpoint_test(&state, true)) {
        fprintf(stderr,
                "FINAL VERIFY FAILED at op=%" PRIu64 ": %s\n",
                state.operation, state.error.message);
        pfs3_image_close(&state.image);
        fclose(state.journal);
        return 1;
    }

    if (!sync_image(&state.image)) {
        fprintf(stderr, "FINAL SYNC FAILED: %s\n",
                strerror(errno));
        pfs3_image_close(&state.image);
        fclose(state.journal);
        return 1;
    }
    pfs3_image_close(&state.image);
    fprintf(state.journal, "# PASS final-op=%" PRIu64 "\n",
            state.operation);
    fclose(state.journal);

    printf("\nFULL TEST PASS: %" PRIu64
           " mixed mutations plus setup/finalisation.\n",
           state.mutations);
    printf("RAM copy contains P5A00.DAT through P5A05.DAT "
           "for Amiberry testing.\n");
    printf("Journal: %s\n", journal_path);
    return 0;
}

#endif /* PFS3_FULLTEST_NO_MAIN */
