#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L
#include "pfs3.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct entry_list {
    struct pfs3_dir_entry *items;
    size_t count;
    size_t capacity;
};

struct compare_stats {
    uint64_t files;
    uint64_t directories;
    uint64_t bytes;
};

static int collect_cb(const struct pfs3_dir_entry *entry, void *userdata)
{
    struct entry_list *list = userdata;
    if (list->count == list->capacity) {
        size_t next_capacity = list->capacity ? list->capacity * 2u : 64u;
        struct pfs3_dir_entry *next = realloc(list->items,
                                              next_capacity * sizeof(*next));
        if (!next) return 1;
        list->items = next;
        list->capacity = next_capacity;
    }
    list->items[list->count++] = *entry;
    return 0;
}

static int entry_name_cmp(const void *left, const void *right)
{
    const struct pfs3_dir_entry *a = left;
    const struct pfs3_dir_entry *b = right;
    return strcmp(a->name, b->name);
}

static bool load_dir(struct pfs3_volume *volume, uint32_t anode,
                     struct entry_list *list, struct pfs3_error *error)
{
    memset(list, 0, sizeof(*list));
    if (!pfs3_list_directory(volume, anode, collect_cb, list, error)) return false;
    qsort(list->items, list->count, sizeof(*list->items), entry_name_cmp);
    return true;
}

static void free_list(struct entry_list *list)
{
    free(list->items);
    memset(list, 0, sizeof(*list));
}

static bool join_path(const char *parent, const char *name,
                      char output[PFS3_MAX_PATH])
{
    int length;
    if (strcmp(parent, "/") == 0)
        length = snprintf(output, PFS3_MAX_PATH, "/%s", name);
    else
        length = snprintf(output, PFS3_MAX_PATH, "%s/%s", parent, name);
    return length > 0 && (size_t)length < PFS3_MAX_PATH;
}

static bool compare_file_bytes(struct pfs3_volume *a, struct pfs3_volume *b,
                               const char *path, uint64_t expected_size,
                               struct pfs3_error *error)
{
    uint8_t *left = NULL, *right = NULL;
    size_t left_size = 0u, right_size = 0u;
    bool ok = false;
    if (!pfs3_read_file(a, path, &left, &left_size, error)) goto out;
    if (!pfs3_read_file(b, path, &right, &right_size, error)) goto out;
    if (left_size != right_size || left_size != expected_size ||
        (left_size && memcmp(left, right, left_size) != 0)) {
        snprintf(error->message, sizeof(error->message),
                 "file content differs at '%.440s'", path);
        goto out;
    }
    ok = true;
out:
    free(left);
    free(right);
    return ok;
}

static bool compare_directory(struct pfs3_volume *a, uint32_t a_anode,
                              struct pfs3_volume *b, uint32_t b_anode,
                              const char *path, struct compare_stats *stats,
                              struct pfs3_error *error)
{
    struct entry_list left = {0}, right = {0};
    size_t index;
    bool ok = false;
    if (!load_dir(a, a_anode, &left, error) ||
        !load_dir(b, b_anode, &right, error)) goto out;
    if (left.count != right.count) {
        snprintf(error->message, sizeof(error->message),
                 "directory entry count differs at '%.400s': %zu != %zu",
                 path, left.count, right.count);
        goto out;
    }
    for (index = 0u; index < left.count; ++index) {
        const struct pfs3_dir_entry *le = &left.items[index];
        const struct pfs3_dir_entry *re = &right.items[index];
        char child[PFS3_MAX_PATH];
        bool donor;
        if (!join_path(path, le->name, child)) {
            snprintf(error->message, sizeof(error->message), "path too long below '%s'", path);
            goto out;
        }
        donor = strcmp(child, "/C/espeak-data.zip") == 0;
        if (strcmp(le->name, re->name) != 0 || le->type != re->type ||
            le->size != re->size || le->protection != re->protection ||
            strcmp(le->comment, re->comment) != 0) {
            snprintf(error->message, sizeof(error->message),
                     "entry metadata differs at '%.440s'", child);
            goto out;
        }
        if (!donor &&
            (le->creation_day != re->creation_day ||
             le->creation_minute != re->creation_minute ||
             le->creation_tick != re->creation_tick)) {
            snprintf(error->message, sizeof(error->message),
                     "entry timestamp differs at '%.440s'", child);
            goto out;
        }
        if (pfs3_type_is_directory(le->type)) {
            stats->directories++;
            if (!compare_directory(a, le->anode, b, re->anode,
                                   child, stats, error)) goto out;
        } else if (pfs3_type_is_file(le->type)) {
            if (!compare_file_bytes(a, b, child, le->size, error)) goto out;
            stats->files++;
            stats->bytes += le->size;
            if ((stats->files % 1000u) == 0u) {
                printf("PASS compared %" PRIu64 " files\n", stats->files);
                fflush(stdout);
            }
        } else {
            snprintf(error->message, sizeof(error->message),
                     "unsupported object type %d at '%.420s'", le->type, child);
            goto out;
        }
    }
    ok = true;
out:
    free_list(&left);
    free_list(&right);
    return ok;
}

int main(int argc, char **argv)
{
    struct pfs3_image image_a = {0}, image_b = {0};
    struct pfs3_volume volume_a, volume_b;
    struct pfs3_open_options options = {0};
    struct pfs3_error error = {{0}};
    struct compare_stats stats = {0};
    bool ok = false;

    if (argc != 3) {
        fprintf(stderr, "Usage: %s ORIGINAL.hdf MODIFIED.hdf\n", argv[0]);
        return 2;
    }
    if (!pfs3_image_open(&image_a, argv[1], &error) ||
        !pfs3_volume_open(&volume_a, &image_a, &options, &error) ||
        !pfs3_image_open(&image_b, argv[2], &error) ||
        !pfs3_volume_open(&volume_b, &image_b, &options, &error)) goto done;

    if (volume_a.root.disk_type != volume_b.root.disk_type ||
        volume_a.fs_block_size != volume_b.fs_block_size ||
        strcmp(volume_a.root.volume_name, volume_b.root.volume_name) != 0 ||
        volume_a.root.blocks_free != volume_b.root.blocks_free ||
        volume_a.root.reserved_free != volume_b.root.reserved_free) {
        snprintf(error.message, sizeof(error.message),
                 "volume identity or free counts differ");
        goto done;
    }
    stats.directories = 1u;
    if (!compare_directory(&volume_a, PFS3_ANODE_ROOTDIR,
                           &volume_b, PFS3_ANODE_ROOTDIR,
                           "/", &stats, &error)) goto done;
    ok = true;

done:
    pfs3_image_close(&image_b);
    pfs3_image_close(&image_a);
    if (!ok) {
        fprintf(stderr, "COMPARE FAIL: %s\n",
                error.message[0] ? error.message : "comparison failed");
        return 1;
    }
    printf("\nLOGICAL IMAGE COMPARE PASS\n"
           "Directories: %" PRIu64 "\nFiles:       %" PRIu64
           "\nBytes:       %" PRIu64 "\n"
           "All file bytes and all metadata match; only the restored donor's timestamp is allowed to differ.\n",
           stats.directories, stats.files, stats.bytes);
    return 0;
}
