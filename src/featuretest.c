#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L
#include "pfs3.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct stats { unsigned files, dirs; uint64_t bytes; };

static void die(const char *step, const struct pfs3_error *e) {
    fprintf(stderr, "FAIL %-28s %s\n", step, e && e->message[0] ? e->message : "unknown error");
    exit(1);
}
static void pass(const char *step) { printf("PASS %s\n", step); }
static void expect(bool ok, const char *step, struct pfs3_error *e) { if (!ok) die(step, e); pass(step); }

static int count_cb(const struct pfs3_dir_entry *entry, void *userdata) {
    struct stats *s = userdata;
    if (pfs3_type_is_directory(entry->type)) s->dirs++;
    else if (pfs3_type_is_file(entry->type)) { s->files++; s->bytes += entry->size; }
    return 0;
}

static void check_data(struct pfs3_volume *v, const char *path,
                       const void *expected, size_t expected_size,
                       struct pfs3_error *e, const char *step) {
    uint8_t *data = NULL; size_t size = 0;
    if (!pfs3_read_file(v, path, &data, &size, e)) die(step, e);
    if (size != expected_size || (size && memcmp(data, expected, size) != 0)) {
        free(data); fprintf(stderr, "FAIL %-28s content mismatch\n", step); exit(1);
    }
    free(data); pass(step);
}

static void expect_missing(struct pfs3_volume *v, const char *path, const char *step) {
    struct pfs3_dir_entry ent; struct pfs3_error e = {{0}}; bool root = false;
    if (pfs3_lookup_path(v, path, &ent, &root, &e)) {
        fprintf(stderr, "FAIL %-28s object still exists\n", step); exit(1);
    }
    pass(step);
}

int main(int argc, char **argv) {
    const char *image = argc > 1 ? argv[1] : "/dev/shm/libpfs3-featuretest.img";
    struct pfs3_error e = {{0}};
    struct pfs3_image img;
    struct pfs3_volume v;
    struct pfs3_open_options o = {0};
    static const char alpha[] = "alpha\n";
    static const char beta[] = "beta-data\n";
    static const char tail[] = "tail\n";
    uint8_t large[256 * 1024];
    struct stats s = {0};

    for (size_t i = 0; i < sizeof(large); ++i) large[i] = (uint8_t)(i * 37u + 11u);
    unlink(image);
    expect(pfs3_lab_format(image, 32u * 1024u * 1024u, "FEATURETEST", &e), "format disposable image", &e);
    o.raw = true;
    expect(pfs3_image_open_rw(&img, image, &e), "open writable", &e);
    expect(pfs3_volume_open(&v, &img, &o, &e), "open volume", &e);

    expect(pfs3_make_directory(&v, "/LIBPFS3", &e), "mkdir /LIBPFS3", &e);
    expect(pfs3_make_directory(&v, "/LIBPFS3/Copy", &e), "mkdir nested Copy", &e);
    expect(pfs3_make_directory(&v, "/LIBPFS3/Move", &e), "mkdir nested Move", &e);
    expect(pfs3_make_directory(&v, "/LIBPFS3/Deep", &e), "mkdir nested Deep", &e);
    expect(pfs3_make_directory(&v, "/LIBPFS3/Deep/Level1", &e), "mkdir Level1", &e);
    expect(pfs3_make_directory(&v, "/LIBPFS3/Deep/Level1/Level2", &e), "mkdir Level2", &e);
    expect(pfs3_make_directory(&v, "/LIBPFS3/Deep/Level1/Level2/Level3", &e), "mkdir Level3", &e);

    expect(pfs3_write_file(&v, "/LIBPFS3/Copy/alpha.txt", alpha, sizeof(alpha)-1, false, &e), "create nested file", &e);
    check_data(&v, "/LIBPFS3/Copy/alpha.txt", alpha, sizeof(alpha)-1, &e, "read nested file");
    expect(pfs3_write_file(&v, "/LIBPFS3/Copy/alpha.txt", beta, sizeof(beta)-1, true, &e), "overwrite nested file", &e);
    expect(pfs3_append_file(&v, "/LIBPFS3/Copy/alpha.txt", tail, sizeof(tail)-1, &e), "append nested file", &e);
    {
        char merged[sizeof(beta)+sizeof(tail)-2];
        memcpy(merged, beta, sizeof(beta)-1); memcpy(merged+sizeof(beta)-1, tail, sizeof(tail)-1);
        check_data(&v, "/LIBPFS3/Copy/alpha.txt", merged, sizeof(merged), &e, "verify append content");
    }
    expect(pfs3_truncate_file(&v, "/LIBPFS3/Copy/alpha.txt", 4, &e), "truncate nested file", &e);
    check_data(&v, "/LIBPFS3/Copy/alpha.txt", "beta", 4, &e, "verify truncated content");

    expect(pfs3_set_comment(&v, "/LIBPFS3/Copy/alpha.txt", "libPFS3 feature test", &e), "set file comment", &e);
    expect(pfs3_set_protection(&v, "/LIBPFS3/Copy/alpha.txt", 0x0f, &e), "set protection bits", &e);
    expect(pfs3_rename_object(&v, "/LIBPFS3/Copy/alpha.txt", "/LIBPFS3/Copy/renamed.txt", &e), "rename in directory", &e);
    expect(pfs3_rename_object(&v, "/LIBPFS3/Copy/renamed.txt", "/LIBPFS3/Move/moved.txt", &e), "move between directories", &e);
    check_data(&v, "/LIBPFS3/Move/moved.txt", "beta", 4, &e, "verify moved file");
    expect_missing(&v, "/LIBPFS3/Copy/renamed.txt", "old move path absent");

    expect(pfs3_write_file(&v, "/LIBPFS3/Deep/Level1/Level2/Level3/large.bin", large, sizeof(large), false, &e), "write deep large file", &e);
    check_data(&v, "/LIBPFS3/Deep/Level1/Level2/Level3/large.bin", large, sizeof(large), &e, "verify deep large file");

    expect(pfs3_rename_object(&v, "/LIBPFS3/Deep/Level1/Level2", "/LIBPFS3/Move/Branch", &e), "move populated directory", &e);
    check_data(&v, "/LIBPFS3/Move/Branch/Level3/large.bin", large, sizeof(large), &e, "verify moved subtree");
    expect_missing(&v, "/LIBPFS3/Deep/Level1/Level2", "old subtree path absent");

    {
        for (unsigned i = 0; i < 200; ++i) {
            char path[128], data[32];
            snprintf(path, sizeof(path), "/LIBPFS3/Copy/F%03u.dat", i);
            snprintf(data, sizeof(data), "record-%03u", i);
            if (!pfs3_write_file(&v, path, data, strlen(data), false, &e))
                die("grow directory to 200 files", &e);
        }
        pass("grow directory to 200 files");
        expect(pfs3_verify(&v, &e), "verify expanded directory", &e);

        for (unsigned i = 20; i < 190; ++i) {
            char path[128];
            snprintf(path, sizeof(path), "/LIBPFS3/Copy/F%03u.dat", i);
            if (!pfs3_remove_object(&v, path, false, &e)) die("prune expanded directory", &e);
        }
        pass("prune expanded directory");
        expect(pfs3_verify(&v, &e), "verify pruned directory", &e);

        for (unsigned i = 200; i < 320; ++i) {
            char path[128], data[32];
            snprintf(path, sizeof(path), "/LIBPFS3/Copy/F%03u.dat", i);
            snprintf(data, sizeof(data), "reuse-%03u", i);
            if (!pfs3_write_file(&v, path, data, strlen(data), false, &e))
                die("regrow pruned directory", &e);
        }
        pass("regrow pruned directory");
    }

    expect(pfs3_remove_object(&v, "/LIBPFS3/Copy/F010.dat", false, &e), "delete nested file", &e);
    expect_missing(&v, "/LIBPFS3/Copy/F010.dat", "deleted file absent");
    expect(pfs3_remove_object(&v, "/LIBPFS3/Move/Branch", true, &e), "recursive subtree delete", &e);
    expect_missing(&v, "/LIBPFS3/Move/Branch", "deleted subtree absent");

    expect(pfs3_verify(&v, &e), "full filesystem verify", &e);
    expect(pfs3_sync(&v, &e), "sync image", &e);
    pfs3_image_close(&img);

    expect(pfs3_image_open_rw(&img, image, &e), "reopen writable", &e);
    expect(pfs3_volume_open(&v, &img, &o, &e), "reopen volume", &e);
    expect(pfs3_verify(&v, &e), "verify after reopen", &e);
    expect(pfs3_list_directory(&v, PFS3_ANODE_ROOTDIR, count_cb, &s, &e), "list root after reopen", &e);
    pfs3_image_close(&img);

    printf("\nFEATURE TEST PASS: nested create/read/overwrite/append/truncate, metadata,\n"
           "rename, cross-directory move, populated-directory move, recursive delete,\n"
           "directory expansion/pruning/regrowth, dynamic anodes, sync and reopen verification.\n"
           "Image: %s\nRoot entries: files=%u dirs=%u bytes=%" PRIu64 "\n", image, s.files, s.dirs, s.bytes);
    return 0;
}
