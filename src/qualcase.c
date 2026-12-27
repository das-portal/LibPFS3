#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L
#include "pfs3.h"

#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

struct qc_state {
    const char *profile;
    const char *image_path;
    const char *manifest_path;
    const char *summary_path;
    uint64_t seed;
    unsigned size_mb;
    unsigned scale;
    uint64_t files_verified;
    uint64_t bytes_verified;
    uint64_t operations;
    struct pfs3_image image;
    struct pfs3_volume volume;
    struct pfs3_error error;
    FILE *manifest;
};

static uint8_t qc_pattern_byte(uint32_t seed, uint64_t offset)
{
    uint32_t x = seed ^ (uint32_t)offset ^ (uint32_t)(offset >> 32);
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return (uint8_t)(x + (uint32_t)(offset * UINT64_C(37)));
}

static bool qc_alloc_pattern(size_t size, uint32_t seed, uint8_t **out)
{
    uint8_t *data = malloc(size ? size : 1u);
    size_t i;
    if (!data) return false;
    for (i = 0u; i < size; ++i) data[i] = qc_pattern_byte(seed, i);
    *out = data;
    return true;
}

static void qc_error(struct qc_state *s, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s->error.message, sizeof(s->error.message), fmt, ap);
    va_end(ap);
}

static bool qc_write_summary(struct qc_state *s, const char *status,
                             double elapsed, const char *detail)
{
    FILE *fp;
    if (!s->summary_path) return true;
    fp = fopen(s->summary_path, "w");
    if (!fp) return false;
    fprintf(fp,
            "status=%s\nprofile=%s\nimage=%s\nsize_mb=%u\nscale=%u\n"
            "seed=%" PRIu64 "\noperations=%" PRIu64 "\nfiles_verified=%" PRIu64
            "\nbytes_verified=%" PRIu64 "\nelapsed_seconds=%.3f\n"
            "blocks_free=%" PRIu32 "\nreserved_free=%" PRIu32 "\n",
            status, s->profile, s->image_path, s->size_mb, s->scale,
            s->seed, s->operations, s->files_verified, s->bytes_verified,
            elapsed, s->volume.root.blocks_free, s->volume.root.reserved_free);
    if (detail && *detail) fprintf(fp, "detail=%s\n", detail);
    fclose(fp);
    return true;
}

static void qc_manifest_header(struct qc_state *s)
{
    if (!s->manifest) return;
    fprintf(s->manifest,
            "# libpfs3 qualification manifest v1\n"
            "# profile=%s size_mb=%u scale=%u seed=%" PRIu64 "\n"
            "# fields: state path size seed protection comment\n",
            s->profile, s->size_mb, s->scale, s->seed);
}

static void qc_manifest_file(struct qc_state *s, const char *state,
                             const char *path, uint64_t size, uint32_t seed,
                             unsigned protection, const char *comment)
{
    if (!s->manifest) return;
    fprintf(s->manifest, "%s\t%s\t%" PRIu64 "\t%08" PRIx32 "\t%02x\t%s\n",
            state, path, size, seed, protection & 0xffu, comment ? comment : "");
}

static bool qc_open(struct qc_state *s)
{
    struct pfs3_open_options options;
    memset(&options, 0, sizeof(options));
    options.raw = true;
    if (!pfs3_image_open_rw(&s->image, s->image_path, &s->error)) return false;
    if (!pfs3_volume_open(&s->volume, &s->image, &options, &s->error)) return false;
    return true;
}

static bool qc_reopen(struct qc_state *s)
{
    pfs3_image_close(&s->image);
    memset(&s->image, 0, sizeof(s->image));
    memset(&s->volume, 0, sizeof(s->volume));
    return qc_open(s);
}

static bool qc_mkdir(struct qc_state *s, const char *path)
{
    if (!pfs3_make_directory(&s->volume, path, &s->error)) return false;
    s->operations++;
    return true;
}

static bool qc_write_pattern(struct qc_state *s, const char *path,
                             size_t size, uint32_t seed, bool overwrite)
{
    uint8_t *data = NULL;
    bool ok;
    if (!qc_alloc_pattern(size, seed, &data)) {
        qc_error(s, "host allocation failed for %zu bytes", size);
        return false;
    }
    ok = pfs3_write_file(&s->volume, path, data, size, overwrite, &s->error);
    free(data);
    if (ok) s->operations++;
    return ok;
}

static bool qc_append_pattern(struct qc_state *s, const char *path,
                              size_t size, uint32_t seed)
{
    uint8_t *data = NULL;
    bool ok;
    if (!qc_alloc_pattern(size, seed, &data)) {
        qc_error(s, "host allocation failed for append");
        return false;
    }
    ok = pfs3_append_file(&s->volume, path, data, size, &s->error);
    free(data);
    if (ok) s->operations++;
    return ok;
}

static bool qc_verify_pattern(struct qc_state *s, const char *path,
                              size_t size, uint32_t seed)
{
    uint8_t *data = NULL;
    size_t actual = 0u;
    size_t i;
    if (!pfs3_read_file(&s->volume, path, &data, &actual, &s->error)) return false;
    if (actual != size) {
        free(data);
        qc_error(s, "size mismatch for %s: expected=%zu actual=%zu", path, size, actual);
        return false;
    }
    for (i = 0u; i < actual; ++i) {
        uint8_t expected = qc_pattern_byte(seed, i);
        if (data[i] != expected) {
            uint8_t got = data[i];
            free(data);
            qc_error(s, "data mismatch for %s at byte %zu: expected=%02x actual=%02x",
                     path, i, expected, got);
            return false;
        }
    }
    free(data);
    s->files_verified++;
    s->bytes_verified += actual;
    return true;
}

static bool qc_verify_concat(struct qc_state *s, const char *path,
                             size_t first_size, uint32_t first_seed,
                             size_t second_size, uint32_t second_seed)
{
    uint8_t *data = NULL;
    size_t actual = 0u;
    size_t i;
    if (!pfs3_read_file(&s->volume, path, &data, &actual, &s->error)) return false;
    if (actual != first_size + second_size) {
        free(data);
        qc_error(s, "concat size mismatch for %s", path);
        return false;
    }
    for (i = 0u; i < first_size; ++i) {
        if (data[i] != qc_pattern_byte(first_seed, i)) {
            free(data); qc_error(s, "concat first segment mismatch for %s at %zu", path, i); return false;
        }
    }
    for (i = 0u; i < second_size; ++i) {
        if (data[first_size + i] != qc_pattern_byte(second_seed, i)) {
            free(data); qc_error(s, "concat second segment mismatch for %s at %zu", path, i); return false;
        }
    }
    free(data);
    s->files_verified++;
    s->bytes_verified += actual;
    return true;
}

static bool qc_expect_missing(struct qc_state *s, const char *path)
{
    struct pfs3_dir_entry entry;
    struct pfs3_error local = {{0}};
    bool is_root = false;
    if (pfs3_lookup_path(&s->volume, path, &entry, &is_root, &local)) {
        qc_error(s, "expected missing object still exists: %s", path);
        return false;
    }
    return true;
}

static bool qc_checkpoint(struct qc_state *s, const char *label)
{
    if (!pfs3_verify(&s->volume, &s->error)) return false;
    if (!pfs3_sync(&s->volume, &s->error)) return false;
    printf("PASS %-24s ops=%" PRIu64 " free=%" PRIu32 " reserved=%" PRIu32 "\n",
           label, s->operations, s->volume.root.blocks_free,
           s->volume.root.reserved_free);
    fflush(stdout);
    return true;
}

static bool profile_deep_tree(struct qc_state *s)
{
    char path[PFS3_MAX_PATH] = "";
    char file[PFS3_MAX_PATH];
    unsigned depth = 18u + 4u * s->scale;
    unsigned i;
    if (depth > 42u) depth = 42u;
    for (i = 0u; i < depth; ++i) {
        char part[24];
        snprintf(part, sizeof(part), "/Level%02u", i);
        if (strlen(path) + strlen(part) + 1u >= sizeof(path)) {
            qc_error(s, "deep path exceeds host buffer"); return false;
        }
        strcat(path, part);
        if (!qc_mkdir(s, path)) return false;
        snprintf(file, sizeof(file), "%s/F%02u.bin", path, i);
        if (!qc_write_pattern(s, file, (size_t)(257u + i * 113u),
                              (uint32_t)(s->seed + i), false)) return false;
        qc_manifest_file(s, "present", file, 257u + i * 113u,
                         (uint32_t)(s->seed + i), 0u, "");
        if ((i + 1u) % 8u == 0u && !qc_checkpoint(s, "deep-tree checkpoint")) return false;
    }
    for (i = 0u; i < depth; ++i) {
        char verify_path[PFS3_MAX_PATH] = "";
        unsigned j;
        for (j = 0u; j <= i; ++j) {
            char part[24];
            snprintf(part, sizeof(part), "/Level%02u", j);
            strcat(verify_path, part);
        }
        snprintf(file, sizeof(file), "%s/F%02u.bin", verify_path, i);
        if (!qc_verify_pattern(s, file, (size_t)(257u + i * 113u),
                               (uint32_t)(s->seed + i))) return false;
    }
    return true;
}

static bool profile_directory_churn(struct qc_state *s)
{
    const unsigned count = 240u;
    unsigned cycle, i;
    char path[128];
    uint32_t baseline_free = s->volume.root.blocks_free;
    uint32_t stable_reserved = 0u;
    bool stable_reserved_set = false;

    for (cycle = 0u; cycle < s->scale; ++cycle) {
        if (!qc_mkdir(s, "/GROW")) return false;
        for (i = 0u; i < count; ++i) {
            char data[64];
            snprintf(path, sizeof(path), "/GROW/F%04u.dat", i);
            snprintf(data, sizeof(data), "directory-entry-c%u-%04u-seed-%08" PRIx32,
                     cycle, i, (uint32_t)s->seed);
            if (!pfs3_write_file(&s->volume, path, data, strlen(data), false, &s->error)) return false;
            s->operations++;
            if ((i + 1u) % 200u == 0u && !qc_checkpoint(s, "directory growth")) return false;
        }
        for (i = 0u; i < count; ++i) {
            if (i % 4u != 0u) {
                snprintf(path, sizeof(path), "/GROW/F%04u.dat", i);
                if (!pfs3_remove_object(&s->volume, path, false, &s->error)) return false;
                s->operations++;
            }
        }
        if (!qc_checkpoint(s, "directory prune")) return false;
        for (i = 0u; i < count; ++i) {
            if (i % 4u != 0u) {
                uint32_t seed = (uint32_t)(s->seed ^ (UINT64_C(0x90000000) +
                                                       cycle * 1000u + i));
                size_t size = (size_t)(17u + (i % 251u));
                snprintf(path, sizeof(path), "/GROW/R%04u.dat", i);
                if (!qc_write_pattern(s, path, size, seed, false)) return false;
            }
        }
        for (i = 0u; i < count; ++i) {
            if (i % 4u == 0u) {
                char expected[64];
                uint8_t *actual = NULL;
                size_t actual_size = 0u;
                snprintf(path, sizeof(path), "/GROW/F%04u.dat", i);
                snprintf(expected, sizeof(expected), "directory-entry-c%u-%04u-seed-%08" PRIx32,
                         cycle, i, (uint32_t)s->seed);
                if (!pfs3_read_file(&s->volume, path, &actual, &actual_size, &s->error)) return false;
                if (actual_size != strlen(expected) || memcmp(actual, expected, actual_size) != 0) {
                    free(actual); qc_error(s, "directory survivor mismatch: %s", path); return false;
                }
                free(actual); s->files_verified++; s->bytes_verified += actual_size;
                if (cycle + 1u == s->scale)
                    qc_manifest_file(s, "present", path, actual_size, 0u, 0u, "literal-record");
            } else {
                uint32_t seed = (uint32_t)(s->seed ^ (UINT64_C(0x90000000) +
                                                       cycle * 1000u + i));
                size_t size = (size_t)(17u + (i % 251u));
                snprintf(path, sizeof(path), "/GROW/R%04u.dat", i);
                if (!qc_verify_pattern(s, path, size, seed)) return false;
                if (cycle + 1u == s->scale)
                    qc_manifest_file(s, "present", path, size, seed, 0u, "");
            }
        }
        if (cycle + 1u < s->scale) {
            if (!pfs3_remove_object(&s->volume, "/GROW", true, &s->error)) return false;
            s->operations++;
            if (!pfs3_verify(&s->volume, &s->error)) return false;
            if (s->volume.root.blocks_free != baseline_free) {
                qc_error(s, "directory cycle %u did not recover data blocks", cycle);
                return false;
            }
            if (!stable_reserved_set) {
                stable_reserved = s->volume.root.reserved_free;
                stable_reserved_set = true;
            } else if (s->volume.root.reserved_free != stable_reserved) {
                qc_error(s, "directory cycle %u continued consuming reserved metadata "
                         "(%" PRIu32 " expected, %" PRIu32 " actual)",
                         cycle, stable_reserved, s->volume.root.reserved_free);
                return false;
            }
        }
    }
    return true;
}

static bool profile_tiny_files(struct qc_state *s)
{
    const unsigned count = 800u;
    const unsigned dirs = 8u;
    unsigned cycle, i;
    char path[160];
    uint32_t baseline_free = s->volume.root.blocks_free;
    uint32_t stable_reserved = 0u;
    bool stable_reserved_set = false;

    for (cycle = 0u; cycle < s->scale; ++cycle) {
        if (!qc_mkdir(s, "/TINY")) return false;
        for (i = 0u; i < dirs; ++i) {
            snprintf(path, sizeof(path), "/TINY/D%u", i);
            if (!qc_mkdir(s, path)) return false;
        }
        for (i = 0u; i < count; ++i) {
            uint32_t seed = (uint32_t)(s->seed + UINT64_C(0x10000) +
                                       cycle * 10000u + i);
            size_t size = (size_t)((i * 97u + 13u) % 1024u);
            snprintf(path, sizeof(path), "/TINY/D%u/F%05u.bin", i % dirs, i);
            if (!qc_write_pattern(s, path, size, seed, false)) return false;
            if (i % 31u == 0u) {
                if (!pfs3_set_comment(&s->volume, path, "tiny qualification file", &s->error) ||
                    !pfs3_set_protection(&s->volume, path, (uint8_t)(i & 0xffu), &s->error)) return false;
                s->operations += 2u;
            }
            if ((i + 1u) % 400u == 0u && !qc_checkpoint(s, "tiny-file creation")) return false;
        }
        for (i = 0u; i < count; i += 3u) {
            snprintf(path, sizeof(path), "/TINY/D%u/F%05u.bin", i % dirs, i);
            if (!pfs3_remove_object(&s->volume, path, false, &s->error)) return false;
            s->operations++;
        }
        if (!qc_checkpoint(s, "tiny-file holes")) return false;
        for (i = 0u; i < count; i += 3u) {
            uint32_t seed = (uint32_t)(s->seed ^ UINT64_C(0xa5000000) ^
                                       (uint64_t)cycle * 10000u ^ i);
            size_t size = (size_t)(1u + ((i * 53u) % 1536u));
            snprintf(path, sizeof(path), "/TINY/D%u/R%05u.bin", i % dirs, i);
            if (!qc_write_pattern(s, path, size, seed, false)) return false;
        }
        for (i = 0u; i < count; ++i) {
            uint32_t seed;
            size_t size;
            if (i % 3u == 0u) {
                snprintf(path, sizeof(path), "/TINY/D%u/F%05u.bin", i % dirs, i);
                if (!qc_expect_missing(s, path)) return false;
                seed = (uint32_t)(s->seed ^ UINT64_C(0xa5000000) ^
                                  (uint64_t)cycle * 10000u ^ i);
                size = (size_t)(1u + ((i * 53u) % 1536u));
                snprintf(path, sizeof(path), "/TINY/D%u/R%05u.bin", i % dirs, i);
            } else {
                seed = (uint32_t)(s->seed + UINT64_C(0x10000) +
                                  cycle * 10000u + i);
                size = (size_t)((i * 97u + 13u) % 1024u);
                snprintf(path, sizeof(path), "/TINY/D%u/F%05u.bin", i % dirs, i);
            }
            if (!qc_verify_pattern(s, path, size, seed)) return false;
            if (cycle + 1u == s->scale)
                qc_manifest_file(s, "present", path, size, seed,
                                 i % 31u == 0u ? (i & 0xffu) : 0u,
                                 i % 31u == 0u ? "tiny qualification file" : "");
        }
        if (cycle + 1u < s->scale) {
            if (!pfs3_remove_object(&s->volume, "/TINY", true, &s->error)) return false;
            s->operations++;
            if (!pfs3_verify(&s->volume, &s->error)) return false;
            if (s->volume.root.blocks_free != baseline_free) {
                qc_error(s, "tiny-file cycle %u did not recover data blocks", cycle);
                return false;
            }
            if (!stable_reserved_set) {
                stable_reserved = s->volume.root.reserved_free;
                stable_reserved_set = true;
            } else if (s->volume.root.reserved_free != stable_reserved) {
                qc_error(s, "tiny-file cycle %u continued consuming reserved metadata "
                         "(%" PRIu32 " expected, %" PRIu32 " actual)",
                         cycle, stable_reserved, s->volume.root.reserved_free);
                return false;
            }
        }
    }
    return true;
}

static bool profile_large_files(struct qc_state *s)
{
    static const size_t base_sizes[] = {
        0u, 1u, 127u, 512u, 4097u, 65535u,
        1024u * 1024u, 2u * 1024u * 1024u, 4u * 1024u * 1024u
    };
    size_t max_total = (size_t)s->size_mb * 1024u * 1024u / 2u;
    size_t used = 0u;
    unsigned created = 0u;
    unsigned i;
    char path[128];
    if (!qc_mkdir(s, "/LARGE")) return false;
    for (i = 0u; i < sizeof(base_sizes) / sizeof(base_sizes[0]); ++i) {
        size_t size = base_sizes[i];
        uint32_t seed = (uint32_t)(s->seed + UINT64_C(0x20000) + i);
        if (used + size > max_total) break;
        snprintf(path, sizeof(path), "/LARGE/L%02u.bin", i);
        if (!qc_write_pattern(s, path, size, seed, false)) return false;
        used += size;
        created++;
        qc_manifest_file(s, "present", path, size, seed, 0u, "");
    }
    if (!qc_checkpoint(s, "large-file creation")) return false;
    if (!qc_write_pattern(s, "/LARGE/APPEND.bin", 1024u * 1024u,
                          (uint32_t)(s->seed ^ UINT64_C(0x33330001)), false) ||
        !qc_append_pattern(s, "/LARGE/APPEND.bin", 768u * 1024u,
                           (uint32_t)(s->seed ^ UINT64_C(0x33330002)))) return false;
    if (!qc_verify_concat(s, "/LARGE/APPEND.bin", 1024u * 1024u,
                          (uint32_t)(s->seed ^ UINT64_C(0x33330001)),
                          768u * 1024u,
                          (uint32_t)(s->seed ^ UINT64_C(0x33330002)))) return false;
    qc_manifest_file(s, "present", "/LARGE/APPEND.bin", 1792u * 1024u,
                     0u, 0u, "two deterministic segments");

    if (!qc_write_pattern(s, "/LARGE/TRUNC.bin", 2u * 1024u * 1024u,
                          (uint32_t)(s->seed ^ UINT64_C(0x44440001)), false)) return false;
    if (!pfs3_truncate_file(&s->volume, "/LARGE/TRUNC.bin", 333333u, &s->error)) return false;
    s->operations++;
    if (!qc_verify_pattern(s, "/LARGE/TRUNC.bin", 333333u,
                           (uint32_t)(s->seed ^ UINT64_C(0x44440001)))) return false;
    qc_manifest_file(s, "present", "/LARGE/TRUNC.bin", 333333u,
                     (uint32_t)(s->seed ^ UINT64_C(0x44440001)), 0u, "truncated");

    for (i = 0u; i < created; ++i) {
        size_t size = base_sizes[i];
        uint32_t seed = (uint32_t)(s->seed + UINT64_C(0x20000) + i);
        snprintf(path, sizeof(path), "/LARGE/L%02u.bin", i);
        if (!qc_verify_pattern(s, path, size, seed)) return false;
    }
    return true;
}

static bool profile_metadata(struct qc_state *s)
{
    static const uint8_t protections[] = {0x00u, 0x01u, 0x0fu, 0x55u, 0xaau, 0xffu};
    char path[256], moved[256];
    unsigned i;
    if (!qc_mkdir(s, "/META") || !qc_mkdir(s, "/META/A") || !qc_mkdir(s, "/META/B")) return false;
    for (i = 0u; i < 24u * s->scale; ++i) {
        uint32_t seed = (uint32_t)(s->seed ^ UINT64_C(0x5a5a0000) ^ i);
        size_t size = (size_t)(100u + i * 29u);
        char comment[128];
        snprintf(path, sizeof(path),
                 "/META/A/Long filename %02u - punctuation !#$%%&()+,-.;=@[]^_{}.bin", i);
        snprintf(comment, sizeof(comment), "qualification comment %02u seed %08" PRIx32, i, seed);
        if (!qc_write_pattern(s, path, size, seed, false) ||
            !pfs3_set_comment(&s->volume, path, comment, &s->error) ||
            !pfs3_set_protection(&s->volume, path,
                                 protections[i % (sizeof(protections) / sizeof(protections[0]))],
                                 &s->error)) return false;
        s->operations += 2u;
        snprintf(moved, sizeof(moved),
                 "/META/B/Renamed long file %02u - punctuation !#$%%&()+,-.;=@[]^_{}.bin", i);
        if (!pfs3_rename_object(&s->volume, path, moved, &s->error)) return false;
        s->operations++;
        if (!qc_verify_pattern(s, moved, size, seed)) return false;
        if (!qc_expect_missing(s, path)) return false;
        qc_manifest_file(s, "present", moved, size, seed,
                         protections[i % (sizeof(protections) / sizeof(protections[0]))], comment);
    }
    return true;
}

static bool profile_tree_churn(struct qc_state *s)
{
    unsigned rounds = 30u * s->scale;
    unsigned r, d, f;
    char path[256];
    uint32_t baseline_free = s->volume.root.blocks_free;
    uint32_t baseline_reserved = s->volume.root.reserved_free;

    for (r = 0u; r < rounds; ++r) {
        snprintf(path, sizeof(path), "/CHURN%03u", r);
        if (!qc_mkdir(s, path)) return false;
        for (d = 0u; d < 5u; ++d) {
            snprintf(path, sizeof(path), "/CHURN%03u/D%u", r, d);
            if (!qc_mkdir(s, path)) return false;
            for (f = 0u; f < 12u; ++f) {
                uint32_t seed = (uint32_t)(s->seed + r * 1000u + d * 100u + f);
                size_t size = (size_t)(33u + ((r + d + f) * 71u % 4096u));
                snprintf(path, sizeof(path), "/CHURN%03u/D%u/F%02u.bin", r, d, f);
                if (!qc_write_pattern(s, path, size, seed, false)) return false;
            }
        }
        /* Read back one file before deleting the whole populated subtree. */
        {
            uint32_t seed = (uint32_t)(s->seed + r * 1000u + 4u * 100u + 11u);
            size_t size = (size_t)(33u + ((r + 4u + 11u) * 71u % 4096u));
            snprintf(path, sizeof(path), "/CHURN%03u/D4/F11.bin", r);
            if (!qc_verify_pattern(s, path, size, seed)) return false;
        }
        snprintf(path, sizeof(path), "/CHURN%03u", r);
        if (!pfs3_remove_object(&s->volume, path, true, &s->error)) return false;
        s->operations++;
        if (!qc_expect_missing(s, path)) return false;
        if (!pfs3_verify(&s->volume, &s->error)) return false;
        if (s->volume.root.blocks_free != baseline_free ||
            s->volume.root.reserved_free != baseline_reserved) {
            qc_error(s,
                     "tree churn did not recover exact free space at round %u "
                     "(data %" PRIu32 "->%" PRIu32 ", reserved %" PRIu32 "->%" PRIu32 ")",
                     r, baseline_free, s->volume.root.blocks_free,
                     baseline_reserved, s->volume.root.reserved_free);
            return false;
        }
        if ((r + 1u) % 5u == 0u && !qc_checkpoint(s, "tree churn/reclaim")) return false;
    }
    qc_manifest_file(s, "missing", "/CHURN*", 0u, 0u, 0u,
                     "all generated subtrees recursively deleted; exact space recovered each round");
    return true;
}

static bool run_profile(struct qc_state *s)
{
    if (strcmp(s->profile, "deep-tree") == 0) return profile_deep_tree(s);
    if (strcmp(s->profile, "directory-churn") == 0) return profile_directory_churn(s);
    if (strcmp(s->profile, "tiny-files") == 0) return profile_tiny_files(s);
    if (strcmp(s->profile, "large-files") == 0) return profile_large_files(s);
    if (strcmp(s->profile, "metadata") == 0) return profile_metadata(s);
    if (strcmp(s->profile, "tree-churn") == 0) return profile_tree_churn(s);
    qc_error(s, "unknown profile '%s'", s->profile);
    return false;
}

static void usage(const char *prog)
{
    fprintf(stderr,
            "pfs3qualcase - generated libPFS3 qualification image\n\n"
            "Usage: %s --profile NAME --image /dev/shm/FILE --size-mb N [options]\n\n"
            "Profiles: deep-tree, directory-churn, tiny-files, large-files, metadata, tree-churn\n"
            "Options:\n"
            "  --seed N          deterministic seed\n"
            "  --scale N         workload multiplier 1-4 (default 1)\n"
            "  --manifest PATH   save expected final-state manifest\n"
            "  --summary PATH    save machine-readable case summary\n",
            prog);
}

static double monotonic_seconds(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0.0;
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
}

int main(int argc, char **argv)
{
    struct qc_state s;
    double started;
    bool ok = false;
    int i;
    memset(&s, 0, sizeof(s));
    s.seed = UINT64_C(0x5143415345000001);
    s.size_mb = 32u;
    s.scale = 1u;

    for (i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--profile") == 0 && i + 1 < argc) s.profile = argv[++i];
        else if (strcmp(argv[i], "--image") == 0 && i + 1 < argc) s.image_path = argv[++i];
        else if (strcmp(argv[i], "--size-mb") == 0 && i + 1 < argc) s.size_mb = (unsigned)strtoul(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "--seed") == 0 && i + 1 < argc) s.seed = strtoull(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "--scale") == 0 && i + 1 < argc) s.scale = (unsigned)strtoul(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "--manifest") == 0 && i + 1 < argc) s.manifest_path = argv[++i];
        else if (strcmp(argv[i], "--summary") == 0 && i + 1 < argc) s.summary_path = argv[++i];
        else { usage(argv[0]); return 2; }
    }
    if (!s.profile || !s.image_path || s.size_mb < 8u || s.size_mb > 64u || s.scale < 1u || s.scale > 4u) {
        usage(argv[0]); return 2;
    }
    if (strncmp(s.image_path, "/dev/shm/", 9) != 0) {
        fprintf(stderr, "SAFETY REFUSAL: image must be in /dev/shm\n"); return 2;
    }
    if (s.manifest_path) {
        s.manifest = fopen(s.manifest_path, "w");
        if (!s.manifest) {
            fprintf(stderr, "cannot create manifest %s: %s\n", s.manifest_path, strerror(errno));
            return 2;
        }
        qc_manifest_header(&s);
    }
    started = monotonic_seconds();
    unlink(s.image_path);
    printf("CASE profile=%s size=%uMiB scale=%u seed=%" PRIu64 " image=%s\n",
           s.profile, s.size_mb, s.scale, s.seed, s.image_path);
    if (!pfs3_lab_format(s.image_path, (uint64_t)s.size_mb * 1024u * 1024u,
                         "PFS3QUAL", &s.error) ||
        !qc_open(&s) ||
        !run_profile(&s) ||
        !qc_checkpoint(&s, "profile final audit") ||
        !qc_reopen(&s) ||
        !pfs3_verify(&s.volume, &s.error)) {
        fprintf(stderr, "QUALIFICATION CASE FAIL: %s\n",
                s.error.message[0] ? s.error.message : "unknown error");
        qc_write_summary(&s, "FAIL", monotonic_seconds() - started,
                         s.error.message);
        goto out;
    }
    printf("PASS reopen audit: files-verified=%" PRIu64 " bytes-verified=%" PRIu64 "\n",
           s.files_verified, s.bytes_verified);
    if (!qc_write_summary(&s, "PASS", monotonic_seconds() - started, NULL)) {
        fprintf(stderr, "cannot write summary\n"); goto out;
    }
    ok = true;
out:
    if (s.manifest) fclose(s.manifest);
    pfs3_image_close(&s.image);
    return ok ? 0 : 1;
}
