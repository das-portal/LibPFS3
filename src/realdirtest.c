#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L
#include "pfs3.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define TEST_ROOT "/LIBPFS3.TEST"
#define DONOR_PATH "/C/espeak-data.zip"

struct snapshot_entry {
    struct pfs3_dir_entry entry;
};

struct snapshot {
    struct snapshot_entry *items;
    size_t count;
    size_t capacity;
};

static void clear_error(struct pfs3_error *error)
{
    if (error) error->message[0] = '\0';
}

static void die(const char *step, const struct pfs3_error *error)
{
    fprintf(stderr, "FAIL %-38s %s\n", step,
            error && error->message[0] ? error->message : "unknown error");
    exit(1);
}

static void pass(const char *step)
{
    printf("PASS %s\n", step);
    fflush(stdout);
}

static void expect(bool ok, const char *step, struct pfs3_error *error)
{
    if (!ok) die(step, error);
    pass(step);
}

static void expect_failure(bool ok, const char *step, struct pfs3_error *error)
{
    if (ok) {
        fprintf(stderr, "FAIL %-38s operation unexpectedly succeeded\n", step);
        exit(1);
    }
    clear_error(error);
    pass(step);
}

static void fill_pattern(uint8_t *data, size_t size, uint32_t seed)
{
    uint32_t value = seed ? seed : 1u;
    size_t index;
    for (index = 0; index < size; ++index) {
        value = value * 1664525u + 1013904223u;
        data[index] = (uint8_t)(value >> 24);
    }
}

static void check_data(struct pfs3_volume *volume, const char *path,
                       const void *expected, size_t expected_size,
                       struct pfs3_error *error, const char *step)
{
    uint8_t *actual = NULL;
    size_t actual_size = 0u;
    if (!pfs3_read_file(volume, path, &actual, &actual_size, error)) die(step, error);
    if (actual_size != expected_size ||
        (actual_size && memcmp(actual, expected, actual_size) != 0)) {
        free(actual);
        fprintf(stderr, "FAIL %-38s content mismatch (%zu != %zu)\n",
                step, actual_size, expected_size);
        exit(1);
    }
    free(actual);
    pass(step);
}

static void expect_missing(struct pfs3_volume *volume, const char *path,
                           const char *step)
{
    struct pfs3_dir_entry entry;
    struct pfs3_error error = {{0}};
    bool is_root = false;
    if (pfs3_lookup_path(volume, path, &entry, &is_root, &error)) {
        fprintf(stderr, "FAIL %-38s object still exists\n", step);
        exit(1);
    }
    pass(step);
}

static uint32_t directory_anode(struct pfs3_volume *volume, const char *path,
                                struct pfs3_error *error)
{
    struct pfs3_dir_entry entry;
    bool is_root = false;
    if (strcmp(path, "/") == 0) return PFS3_ANODE_ROOTDIR;
    if (!pfs3_lookup_path(volume, path, &entry, &is_root, error)) return 0u;
    if (!pfs3_type_is_directory(entry.type)) {
        snprintf(error->message, sizeof(error->message), "'%s' is not a directory", path);
        return 0u;
    }
    return entry.anode;
}

static int snapshot_callback(const struct pfs3_dir_entry *entry, void *userdata)
{
    struct snapshot *snapshot = userdata;
    if (snapshot->count == snapshot->capacity) {
        size_t next_capacity = snapshot->capacity ? snapshot->capacity * 2u : 64u;
        struct snapshot_entry *next = realloc(snapshot->items,
                                               next_capacity * sizeof(*next));
        if (!next) return 1;
        snapshot->items = next;
        snapshot->capacity = next_capacity;
    }
    snapshot->items[snapshot->count++].entry = *entry;
    return 0;
}

static int compare_snapshot_names(const void *left, const void *right)
{
    const struct snapshot_entry *a = left;
    const struct snapshot_entry *b = right;
    return strcmp(a->entry.name, b->entry.name);
}

static void take_snapshot(struct pfs3_volume *volume, const char *path,
                          struct snapshot *snapshot, struct pfs3_error *error)
{
    uint32_t anode = directory_anode(volume, path, error);
    if (!anode) die("resolve snapshot directory", error);
    memset(snapshot, 0, sizeof(*snapshot));
    if (!pfs3_list_directory(volume, anode, snapshot_callback, snapshot, error))
        die("snapshot directory", error);
    qsort(snapshot->items, snapshot->count, sizeof(*snapshot->items),
          compare_snapshot_names);
}

static bool entry_equal(const struct pfs3_dir_entry *a,
                        const struct pfs3_dir_entry *b,
                        bool ignore_anode_and_time)
{
    if (a->type != b->type || a->size != b->size ||
        a->protection != b->protection ||
        strcmp(a->name, b->name) != 0 ||
        strcmp(a->comment, b->comment) != 0) return false;
    if (!ignore_anode_and_time &&
        (a->anode != b->anode || a->creation_day != b->creation_day ||
         a->creation_minute != b->creation_minute ||
         a->creation_tick != b->creation_tick)) return false;
    return true;
}

static void compare_snapshots(const struct snapshot *before,
                              const struct snapshot *after,
                              const char *ignore_name,
                              const char *step)
{
    size_t bi = 0u, ai = 0u;
    while (bi < before->count || ai < after->count) {
        while (bi < before->count && ignore_name &&
               strcmp(before->items[bi].entry.name, ignore_name) == 0) bi++;
        while (ai < after->count && ignore_name &&
               strcmp(after->items[ai].entry.name, ignore_name) == 0) ai++;
        if (bi == before->count || ai == after->count) break;
        if (!entry_equal(&before->items[bi].entry, &after->items[ai].entry, false)) {
            fprintf(stderr, "FAIL %-38s metadata differs for '%s'/'%s'\n",
                    step, before->items[bi].entry.name, after->items[ai].entry.name);
            exit(1);
        }
        bi++; ai++;
    }
    while (bi < before->count && ignore_name &&
           strcmp(before->items[bi].entry.name, ignore_name) == 0) bi++;
    while (ai < after->count && ignore_name &&
           strcmp(after->items[ai].entry.name, ignore_name) == 0) ai++;
    if (bi != before->count || ai != after->count) {
        fprintf(stderr, "FAIL %-38s entry set differs\n", step);
        exit(1);
    }
    pass(step);
}

static void free_snapshot(struct snapshot *snapshot)
{
    free(snapshot->items);
    memset(snapshot, 0, sizeof(*snapshot));
}

static void verify_metadata(struct pfs3_volume *volume, const char *path,
                            uint8_t protection, const char *comment,
                            struct pfs3_error *error, const char *step)
{
    struct pfs3_dir_entry entry;
    bool is_root = false;
    if (!pfs3_lookup_path(volume, path, &entry, &is_root, error)) die(step, error);
    if (entry.protection != protection || strcmp(entry.comment, comment) != 0) {
        fprintf(stderr, "FAIL %-38s metadata mismatch P=%02x/%02x C='%s'/'%s'\n",
                step, entry.protection, protection, entry.comment, comment);
        exit(1);
    }
    pass(step);
}

static void reopen(struct pfs3_image *image, struct pfs3_volume *volume,
                   const char *path, struct pfs3_error *error,
                   const char *step)
{
    struct pfs3_open_options options = {0};
    pfs3_image_close(image);
    expect(pfs3_image_open_rw(image, path, error), "reopen image writable", error);
    expect(pfs3_volume_open(volume, image, &options, error), step, error);
}

int main(int argc, char **argv)
{
    const char *image_path;
    struct pfs3_image image = {0};
    struct pfs3_volume volume;
    struct pfs3_open_options options = {0};
    struct pfs3_error error = {{0}};
    struct snapshot root_before, c_before, root_after, c_after;
    uint8_t *donor = NULL, *large = NULL, *overwrite = NULL;
    uint8_t *fragmented = NULL, *filler = NULL;
    size_t donor_size = 0u;
    const size_t large_size = 256u * 1024u;
    const size_t overwrite_size = 384u * 1024u;
    const size_t fragmented_size = 200u * 1024u;
    uint32_t baseline_free, baseline_reserved_free;
    struct pfs3_dir_entry donor_entry;
    bool donor_root = false;
    const char *long_name =
        "/LIBPFS3.TEST/A/B/This_is_a_very_long_PFS3_filename_created_by_the_Linux_writer_0123456789.txt";
    const char *long_comment =
        "Real-HDF directory-extension test: this comment is deliberately long enough to exercise packed extra fields while preserving all existing Apex metadata.";
    unsigned index;

    if (argc != 2) {
        fprintf(stderr, "Usage: %s /dev/shm/libpfs3-*.hdf\n", argv[0]);
        return 2;
    }
    image_path = argv[1];
    if (strncmp(image_path, "/dev/shm/libpfs3-", 17) != 0) {
        fprintf(stderr, "REFUSED: realdirtest only writes disposable /dev/shm/libpfs3-* copies\n");
        return 2;
    }

    expect(pfs3_image_open_rw(&image, image_path, &error), "open disposable real HDF copy", &error);
    expect(pfs3_volume_open(&volume, &image, &options, &error), "open RDB PFS3 partition", &error);
    if (!volume.split_anodes || !volume.dir_extension || volume.partition.offset_bytes == 0u) {
        fprintf(stderr, "FAIL image does not exercise split-anode/dirext/RDB geometry\n");
        return 1;
    }
    baseline_free = volume.root.blocks_free;
    baseline_reserved_free = volume.root.reserved_free;

    expect(pfs3_verify(&volume, &error), "baseline full filesystem audit", &error);
    take_snapshot(&volume, "/", &root_before, &error);
    take_snapshot(&volume, "/C", &c_before, &error);
    expect(pfs3_lookup_path(&volume, DONOR_PATH, &donor_entry, &donor_root, &error),
           "locate temporary donor file", &error);
    expect(pfs3_read_file(&volume, DONOR_PATH, &donor, &donor_size, &error),
           "read donor for exact restoration", &error);
    expect(pfs3_remove_object(&volume, DONOR_PATH, false, &error),
           "reclaim donor data blocks", &error);
    expect(pfs3_verify(&volume, &error), "audit after donor deletion", &error);

    expect(pfs3_make_directory(&volume, TEST_ROOT, &error), "mkdir test root", &error);
    expect(pfs3_make_directory(&volume, TEST_ROOT "/A", &error), "mkdir level A", &error);
    expect(pfs3_make_directory(&volume, TEST_ROOT "/A/B", &error), "mkdir level B", &error);
    expect(pfs3_make_directory(&volume, TEST_ROOT "/A/B/C", &error), "mkdir level C", &error);
    expect(pfs3_make_directory(&volume, TEST_ROOT "/MOVE", &error), "mkdir move target", &error);
    expect_failure(pfs3_make_directory(&volume, TEST_ROOT "/A", &error),
                   "reject duplicate directory", &error);
    expect(pfs3_verify(&volume, &error), "audit nested directory creation", &error);

    large = malloc(large_size);
    overwrite = malloc(overwrite_size);
    fragmented = malloc(fragmented_size);
    if (!large || !overwrite || !fragmented) die("allocate test patterns", &error);
    fill_pattern(large, large_size, 0x12345678u);
    fill_pattern(overwrite, overwrite_size, 0x89abcdefu);
    fill_pattern(fragmented, fragmented_size, 0x55aa33ccu);

    expect(pfs3_write_file(&volume, TEST_ROOT "/EMPTY", "", 0u, false, &error),
           "create empty file", &error);
    expect(pfs3_write_file(&volume, TEST_ROOT "/A/B/ONE.BIN", "Z", 1u, false, &error),
           "create one-byte file", &error);
    expect(pfs3_write_file(&volume, long_name, large, 4096u, false, &error),
           "create long-name nested file", &error);
    expect(pfs3_write_file(&volume, TEST_ROOT "/A/LARGE.BIN", large, large_size,
                           false, &error), "create deep large file", &error);
    check_data(&volume, TEST_ROOT "/A/LARGE.BIN", large, large_size, &error,
               "read back deep large file");
    expect(pfs3_set_comment(&volume, long_name, long_comment, &error),
           "set long directory-extension comment", &error);
    expect(pfs3_set_protection(&volume, long_name, 0x0fu, &error),
           "set Amiga protection bits", &error);
    verify_metadata(&volume, long_name, 0x0fu, long_comment, &error,
                    "verify comment and protection");
    expect(pfs3_set_comment(&volume, TEST_ROOT "/A/B", "Directory metadata survives moves", &error),
           "set directory comment", &error);
    expect(pfs3_set_protection(&volume, TEST_ROOT "/A/B", 0x05u, &error),
           "set directory protection", &error);
    verify_metadata(&volume, TEST_ROOT "/A/B", 0x05u,
                    "Directory metadata survives moves", &error,
                    "verify directory metadata");
    expect(pfs3_verify(&volume, &error), "audit long names and metadata", &error);

    expect(pfs3_write_file(&volume, TEST_ROOT "/A/LARGE.BIN", overwrite,
                           overwrite_size, true, &error), "overwrite with larger data", &error);
    expect(pfs3_append_file(&volume, TEST_ROOT "/A/LARGE.BIN", "TAIL", 4u, &error),
           "append nested file", &error);
    expect(pfs3_truncate_file(&volume, TEST_ROOT "/A/LARGE.BIN", 12345u, &error),
           "truncate nested file", &error);
    check_data(&volume, TEST_ROOT "/A/LARGE.BIN", overwrite, 12345u, &error,
               "verify overwritten/truncated content");

    expect(pfs3_rename_object(&volume, TEST_ROOT "/A/B/ONE.BIN",
                              TEST_ROOT "/A/B/RENAMED.BIN", &error),
           "rename file in same directory", &error);
    expect(pfs3_rename_object(&volume, TEST_ROOT "/A/B/RENAMED.BIN",
                              TEST_ROOT "/MOVE/MOVED.BIN", &error),
           "move file between parents", &error);
    check_data(&volume, TEST_ROOT "/MOVE/MOVED.BIN", "Z", 1u, &error,
               "verify moved file content");
    expect(pfs3_rename_object(&volume, TEST_ROOT "/A/B",
                              TEST_ROOT "/MOVE/BRANCH", &error),
           "move populated directory", &error);
    check_data(&volume,
               TEST_ROOT "/MOVE/BRANCH/This_is_a_very_long_PFS3_filename_created_by_the_Linux_writer_0123456789.txt",
               large, 4096u, &error, "verify moved long-name file");
    verify_metadata(&volume, TEST_ROOT "/MOVE/BRANCH", 0x05u,
                    "Directory metadata survives moves", &error,
                    "verify moved directory metadata");
    expect_failure(pfs3_rename_object(&volume, TEST_ROOT "/MOVE",
                                      TEST_ROOT "/MOVE/BRANCH/C/INVALID", &error),
                   "reject move into descendant", &error);
    expect(pfs3_verify(&volume, &error), "audit rename and cross-parent moves", &error);

    expect(pfs3_make_directory(&volume, TEST_ROOT "/GROW", &error),
           "mkdir directory-growth target", &error);
    for (index = 0u; index < 240u; ++index) {
        char path[160], data[32];
        int length;
        snprintf(path, sizeof(path), TEST_ROOT "/GROW/F%03u.dat", index);
        length = snprintf(data, sizeof(data), "record-%03u", index);
        if (!pfs3_write_file(&volume, path, data, (size_t)length, false, &error))
            die("grow real directory to 240 files", &error);
    }
    pass("grow real directory to 240 files");
    expect(pfs3_verify(&volume, &error), "audit expanded real directory", &error);
    for (index = 20u; index < 220u; ++index) {
        char path[160];
        snprintf(path, sizeof(path), TEST_ROOT "/GROW/F%03u.dat", index);
        if (!pfs3_remove_object(&volume, path, false, &error))
            die("prune real directory", &error);
    }
    pass("prune 200 directory entries");
    expect(pfs3_verify(&volume, &error), "audit pruned real directory", &error);
    for (index = 240u; index < 400u; ++index) {
        char path[160], data[32];
        int length;
        snprintf(path, sizeof(path), TEST_ROOT "/GROW/F%03u.dat", index);
        length = snprintf(data, sizeof(data), "reuse-%03u", index);
        if (!pfs3_write_file(&volume, path, data, (size_t)length, false, &error))
            die("regrow real directory", &error);
    }
    pass("regrow directory with 160 entries");
    expect_failure(pfs3_remove_object(&volume, TEST_ROOT "/GROW", false, &error),
                   "reject non-recursive populated delete", &error);
    expect(pfs3_verify(&volume, &error), "audit directory prune/regrowth", &error);

    expect(pfs3_make_directory(&volume, TEST_ROOT "/FRAG", &error),
           "mkdir fragmentation target", &error);
    for (index = 0u; index < 20u; ++index) {
        char path[160];
        snprintf(path, sizeof(path), TEST_ROOT "/FRAG/S%02u.BIN", index);
        if (!pfs3_write_file(&volume, path, large, 24u * 1024u, false, &error))
            die("create fragmentation stripes", &error);
    }
    pass("create 20 allocation stripes");
    {
        uint32_t available = volume.root.blocks_free - volume.root.always_free;
        uint32_t leave = 96u;
        uint32_t filler_blocks = available > leave ? available - leave : 0u;
        size_t filler_size = (size_t)filler_blocks * volume.fs_block_size;
        if (filler_blocks < 128u) {
            fprintf(stderr, "FAIL insufficient free space for fragmentation test (%" PRIu32 " blocks)\n",
                    available);
            return 1;
        }
        filler = malloc(filler_size ? filler_size : 1u);
        if (!filler) die("allocate fragmentation filler", &error);
        fill_pattern(filler, filler_size, 0xa5a5f00du);
        expect(pfs3_write_file(&volume, TEST_ROOT "/FRAG/FILLER.BIN", filler,
                               filler_size, false, &error),
               "consume remaining contiguous free space", &error);
    }
    for (index = 0u; index < 20u; index += 2u) {
        char path[160];
        snprintf(path, sizeof(path), TEST_ROOT "/FRAG/S%02u.BIN", index);
        if (!pfs3_remove_object(&volume, path, false, &error))
            die("open alternating fragmented holes", &error);
    }
    pass("open alternating fragmented holes");
    expect(pfs3_write_file(&volume, TEST_ROOT "/FRAG/MULTIEXT.BIN", fragmented,
                           fragmented_size, false, &error),
           "write file through fragmented holes", &error);
    check_data(&volume, TEST_ROOT "/FRAG/MULTIEXT.BIN", fragmented,
               fragmented_size, &error, "read fragmented multi-extent file");
    expect(pfs3_verify(&volume, &error), "audit fragmented allocation", &error);

    expect(pfs3_sync(&volume, &error), "sync before reopen checkpoint", &error);
    reopen(&image, &volume, image_path, &error, "reopen RDB PFS3 volume");
    expect(pfs3_verify(&volume, &error), "audit after close/reopen checkpoint", &error);
    check_data(&volume, TEST_ROOT "/FRAG/MULTIEXT.BIN", fragmented,
               fragmented_size, &error, "verify fragmented file after reopen");

    expect(pfs3_remove_object(&volume, TEST_ROOT, true, &error),
           "recursive delete complete test tree", &error);
    expect_missing(&volume, TEST_ROOT, "confirm test tree removed");
    expect(pfs3_write_file(&volume, DONOR_PATH, donor, donor_size, false, &error),
           "restore exact donor file", &error);
    if (donor_entry.comment[0])
        expect(pfs3_set_comment(&volume, DONOR_PATH, donor_entry.comment, &error),
               "restore donor comment", &error);
    if (donor_entry.protection)
        expect(pfs3_set_protection(&volume, DONOR_PATH, donor_entry.protection, &error),
               "restore donor protection", &error);
    check_data(&volume, DONOR_PATH, donor, donor_size, &error,
               "verify restored donor bytes");
    expect(pfs3_verify(&volume, &error), "final full filesystem audit", &error);
    if (volume.root.blocks_free != baseline_free ||
        volume.root.reserved_free != baseline_reserved_free) {
        fprintf(stderr,
                "FAIL free-space leak: data %" PRIu32 "->%" PRIu32
                ", reserved %" PRIu32 "->%" PRIu32 "\n",
                baseline_free, volume.root.blocks_free,
                baseline_reserved_free, volume.root.reserved_free);
        return 1;
    }
    pass("exact data/reserved free-count recovery");

    take_snapshot(&volume, "/", &root_after, &error);
    take_snapshot(&volume, "/C", &c_after, &error);
    compare_snapshots(&root_before, &root_after, NULL,
                      "preserve original root metadata");
    compare_snapshots(&c_before, &c_after, "espeak-data.zip",
                      "preserve existing /C metadata");

    expect(pfs3_sync(&volume, &error), "final sync", &error);
    reopen(&image, &volume, image_path, &error, "final reopen RDB PFS3 volume");
    expect(pfs3_verify(&volume, &error), "final audit after reopen", &error);
    check_data(&volume, DONOR_PATH, donor, donor_size, &error,
               "final donor verification after reopen");
    pfs3_image_close(&image);

    free_snapshot(&root_before); free_snapshot(&c_before);
    free_snapshot(&root_after); free_snapshot(&c_after);
    free(donor); free(large); free(overwrite); free(fragmented); free(filler);

    printf("\nREAL-HDF DIRECTORY TEST PASS\n"
           "Image: %s\n"
           "Validated: RDB offset, split anodes, directory extensions, nested writes,\n"
           "long names/comments, metadata, overwrite/append/truncate, file and directory\n"
           "moves, descendant-cycle rejection, directory growth/pruning/regrowth,\n"
           "fragmented allocation, recursive cleanup, exact free-count recovery, and reopen.\n",
           image_path);
    return 0;
}
