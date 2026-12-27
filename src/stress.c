#define _POSIX_C_SOURCE 200809L
#include "pfs3.h"

#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#define SLOT_COUNT 32
#define DIR_COUNT 8
#define MAX_MODEL_SIZE 16384

struct slot {
    bool exists;
    char path[PFS3_MAX_PATH];
    uint8_t *data;
    size_t size;
};

struct counters {
    uint64_t create, overwrite, append, truncate, rename_move, remove;
    uint64_t comment, protect, mkdir_rmdir, verify, cycles;
};

static volatile sig_atomic_t stop_requested;
static uint64_t rng_state;

static void on_signal(int sig)
{
    (void)sig;
    stop_requested = 1;
}

static uint64_t rng64(void)
{
    uint64_t x = rng_state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    rng_state = x;
    return x * UINT64_C(2685821657736338717);
}

static uint32_t rnd(uint32_t limit)
{
    return limit ? (uint32_t)(rng64() % limit) : 0;
}

static void fill_random(uint8_t *data, size_t size)
{
    size_t i;
    for (i = 0; i < size; ++i) data[i] = (uint8_t)rng64();
}

static double monotonic_seconds(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
}

static int pi_temp_millic(void)
{
    FILE *fp = fopen("/sys/class/thermal/thermal_zone0/temp", "r");
    int t = -1;
    if (fp) {
        if (fscanf(fp, "%d", &t) != 1) t = -1;
        fclose(fp);
    }
    return t;
}

static void sleep_ms(unsigned ms)
{
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR && !stop_requested) {}
}

static void die_error(const char *what, const struct pfs3_error *error, uint64_t op)
{
    fprintf(stderr, "FAIL at operation %" PRIu64 " during %s: %s\n",
            op, what, error->message[0] ? error->message : "unknown error");
}

static bool open_lab(const char *image_path, struct pfs3_image *image,
                     struct pfs3_volume *volume, struct pfs3_error *error)
{
    struct pfs3_open_options options;
    memset(&options, 0, sizeof(options));
    options.raw = true;
    if (!pfs3_image_open_rw(image, image_path, error)) return false;
    if (!pfs3_volume_open(volume, image, &options, error)) {
        pfs3_image_close(image);
        return false;
    }
    return true;
}

static void clear_slots(struct slot slots[SLOT_COUNT])
{
    unsigned i;
    for (i = 0; i < SLOT_COUNT; ++i) {
        free(slots[i].data);
        memset(&slots[i], 0, sizeof(slots[i]));
    }
}


struct scan_ctx {
    struct pfs3_volume *v;
    struct slot *slots;
    struct pfs3_error *error;
    char prefix[PFS3_MAX_PATH];
    unsigned files;
    bool failed;
};

static bool model_has_path(struct slot slots[SLOT_COUNT], const char *path)
{
    unsigned i;
    for (i = 0; i < SLOT_COUNT; ++i)
        if (slots[i].exists && strcasecmp(slots[i].path, path) == 0) return true;
    return false;
}

static int scan_callback(const struct pfs3_dir_entry *entry, void *userdata)
{
    struct scan_ctx *ctx = userdata;
    char path[PFS3_MAX_PATH];
    if (strcmp(ctx->prefix, "/") == 0) {
        if (strlen(entry->name) + 2u > sizeof(path)) { ctx->failed = true; return -1; }
        path[0] = '/'; strcpy(path + 1, entry->name);
    } else {
        size_t p = strlen(ctx->prefix), n = strlen(entry->name);
        if (p + n + 2u > sizeof(path)) { ctx->failed = true; return -1; }
        memcpy(path, ctx->prefix, p); path[p] = '/'; memcpy(path + p + 1u, entry->name, n + 1u);
    }
    if (pfs3_type_is_directory(entry->type)) {
        struct scan_ctx child = *ctx;
        child.files = 0;
        child.failed = false;
        snprintf(child.prefix, sizeof(child.prefix), "%s", path);
        if (!pfs3_list_directory(ctx->v, entry->anode, scan_callback, &child, ctx->error) || child.failed) {
            ctx->failed = true;
            return -1;
        }
        ctx->files += child.files;
    } else if (pfs3_type_is_file(entry->type)) {
        ctx->files++;
        if (!model_has_path(ctx->slots, path)) {
            snprintf(ctx->error->message, sizeof(ctx->error->message),
                     "unexpected file in image: %.470s", path);
            ctx->failed = true;
            return -1;
        }
    }
    return 0;
}

static bool check_all(struct pfs3_volume *v, struct slot slots[SLOT_COUNT],
                      struct pfs3_error *error)
{
    unsigned i;
    struct scan_ctx scan;
    unsigned expected = 0;
    if (!pfs3_verify(v, error)) return false;
    memset(&scan, 0, sizeof(scan));
    scan.v = v; scan.slots = slots; scan.error = error;
    snprintf(scan.prefix, sizeof(scan.prefix), "/");
    if (!pfs3_list_directory(v, PFS3_ANODE_ROOTDIR, scan_callback, &scan, error) || scan.failed) return false;
    for (i = 0; i < SLOT_COUNT; ++i) if (slots[i].exists) expected++;
    if (scan.files != expected) {
        snprintf(error->message, sizeof(error->message), "file count mismatch image=%u model=%u", scan.files, expected);
        return false;
    }
    for (i = 0; i < SLOT_COUNT; ++i) {
        uint8_t *got = NULL;
        size_t got_size = 0;
        if (!slots[i].exists) continue;
        if (!pfs3_read_file(v, slots[i].path, &got, &got_size, error)) return false;
        if (got_size != slots[i].size || memcmp(got, slots[i].data, got_size) != 0) {
            free(got);
            snprintf(error->message, sizeof(error->message),
                     "content mismatch for model slot %u (%s)", i, slots[i].path);
            return false;
        }
        free(got);
    }
    return true;
}

static bool make_fixed_dirs(struct pfs3_volume *v, struct pfs3_error *error)
{
    unsigned i;
    char path[32];
    for (i = 0; i < DIR_COUNT; ++i) {
        snprintf(path, sizeof(path), "/D%u", i);
        if (!pfs3_make_directory(v, path, error)) return false;
    }
    return true;
}

static bool staged_test(struct pfs3_volume *v, struct pfs3_error *error)
{
    uint8_t a[4097], b[777], *got = NULL;
    size_t got_size = 0, i;
    fill_random(a, sizeof(a));
    fill_random(b, sizeof(b));
#define STEP(expr) do { if (!(expr)) return false; if (!pfs3_verify(v, error)) return false; } while (0)
    STEP(pfs3_make_directory(v, "/Alpha", error));
    STEP(pfs3_make_directory(v, "/Beta", error));
    STEP(pfs3_make_directory(v, "/Alpha/Nested", error));
    STEP(pfs3_write_file(v, "/Alpha/A.bin", a, sizeof(a), false, error));
    if (!pfs3_read_file(v, "/Alpha/A.bin", &got, &got_size, error)) return false;
    if (got_size != sizeof(a) || memcmp(got, a, sizeof(a)) != 0) {
        free(got); snprintf(error->message, sizeof(error->message), "staged initial read mismatch"); return false;
    }
    free(got); got = NULL;
    STEP(pfs3_append_file(v, "/Alpha/A.bin", b, sizeof(b), error));
    STEP(pfs3_truncate_file(v, "/Alpha/A.bin", 1024, error));
    STEP(pfs3_truncate_file(v, "/Alpha/A.bin", 8192, error));
    if (!pfs3_read_file(v, "/Alpha/A.bin", &got, &got_size, error)) return false;
    if (got_size != 8192 || memcmp(got, a, 1024) != 0) {
        free(got); snprintf(error->message, sizeof(error->message), "staged truncate content mismatch"); return false;
    }
    for (i = 1024; i < got_size; ++i) if (got[i] != 0) {
        free(got); snprintf(error->message, sizeof(error->message), "truncate extension was not zero-filled"); return false;
    }
    free(got); got = NULL;
    STEP(pfs3_set_comment(v, "/Alpha/A.bin", "libpfs3 staged test", error));
    STEP(pfs3_set_protection(v, "/Alpha/A.bin", 0x5a, error));
    STEP(pfs3_rename_object(v, "/Alpha/A.bin", "/Alpha/Renamed.bin", error));
    STEP(pfs3_rename_object(v, "/Alpha/Renamed.bin", "/Beta/Moved.bin", error));
    STEP(pfs3_write_file(v, "/Alpha/Nested/Temp.txt", b, sizeof(b), false, error));
    STEP(pfs3_remove_object(v, "/Alpha/Nested", true, error));
    STEP(pfs3_remove_object(v, "/Beta/Moved.bin", false, error));
    STEP(pfs3_remove_object(v, "/Alpha", false, error));
    STEP(pfs3_remove_object(v, "/Beta", false, error));
#undef STEP
    return true;
}

static bool fresh_cycle(const char *image_path, uint64_t size_bytes,
                        struct pfs3_image *image, struct pfs3_volume *volume,
                        struct slot slots[SLOT_COUNT], struct pfs3_error *error)
{
    pfs3_image_close(image);
    clear_slots(slots);
    /* Only this explicitly destructive synthetic stress cycle re-creates its image. */
    if (unlink(image_path) != 0 && errno != ENOENT) return false;
    if (!pfs3_lab_format(image_path, size_bytes, "PFS3LAB", error)) return false;
    if (!open_lab(image_path, image, volume, error)) return false;
    if (!make_fixed_dirs(volume, error)) return false;
    return pfs3_verify(volume, error);
}

static void slot_new_path(struct slot slots[SLOT_COUNT], unsigned idx, char out[PFS3_MAX_PATH])
{
    unsigned tries;
    for (tries = 0; tries < 1000; ++tries) {
        unsigned dir = rnd(DIR_COUNT);
        uint32_t tag = (uint32_t)rng64();
        unsigned j;
        bool clash = false;
        snprintf(out, PFS3_MAX_PATH, "/D%u/F%02u_%08" PRIx32 ".bin", dir, idx, tag);
        for (j = 0; j < SLOT_COUNT; ++j) {
            if (slots[j].exists && strcasecmp(slots[j].path, out) == 0) { clash = true; break; }
        }
        if (!clash) return;
    }
    snprintf(out, PFS3_MAX_PATH, "/D0/F%02u_fallback.bin", idx);
}

static bool random_operation(struct pfs3_volume *v, struct slot slots[SLOT_COUNT],
                             struct counters *c, struct pfs3_error *error)
{
    unsigned idx = rnd(SLOT_COUNT);
    struct slot *s = &slots[idx];
    unsigned op = rnd(9);
    char newpath[PFS3_MAX_PATH];
    bool trace = getenv("PFS3_TRACE") != NULL;

    if (!s->exists) op = 0;
    else if (op == 0) op = 1;
    if (trace) fprintf(stderr, "TRACE slot=%u exists=%d op=%u path=%s\n", idx, s->exists ? 1 : 0, op, s->exists ? s->path : "-");
    switch (op) {
        case 0: {
            size_t n = rnd(8193);
            uint8_t *data = malloc(n ? n : 1u);
            if (!data) { snprintf(error->message, sizeof(error->message), "host allocation failed"); return false; }
            fill_random(data, n);
            slot_new_path(slots, idx, newpath);
            if (trace) fprintf(stderr, "  create %s size=%zu\n", newpath, n);
            if (!pfs3_write_file(v, newpath, data, n, false, error)) { free(data); return false; }
            free(s->data); s->data = data; s->size = n; s->exists = true;
            snprintf(s->path, sizeof(s->path), "%s", newpath);
            c->create++;
            break;
        }
        case 1: {
            size_t n = rnd(16385);
            uint8_t *data = malloc(n ? n : 1u);
            if (!data) return false;
            fill_random(data, n);
            if (!pfs3_write_file(v, s->path, data, n, true, error)) { free(data); return false; }
            free(s->data); s->data = data; s->size = n; c->overwrite++;
            break;
        }
        case 2: {
            size_t add = rnd(2049);
            if (s->size + add > MAX_MODEL_SIZE) add = MAX_MODEL_SIZE - s->size;
            uint8_t *extra = malloc(add ? add : 1u);
            uint8_t *combined = realloc(s->data, s->size + add ? s->size + add : 1u);
            if (!extra || !combined) { free(extra); return false; }
            s->data = combined;
            fill_random(extra, add);
            if (!pfs3_append_file(v, s->path, extra, add, error)) { free(extra); return false; }
            memcpy(s->data + s->size, extra, add); s->size += add; free(extra); c->append++;
            break;
        }
        case 3: {
            size_t n = rnd(16385), old = s->size;
            uint8_t *data = realloc(s->data, n ? n : 1u);
            if (!data) return false;
            s->data = data;
            if (n > old) memset(s->data + old, 0, n - old);
            if (!pfs3_truncate_file(v, s->path, n, error)) return false;
            s->size = n; c->truncate++;
            break;
        }
        case 4:
            slot_new_path(slots, idx, newpath);
            if (trace) fprintf(stderr, "  rename %s -> %s\n", s->path, newpath);
            if (!pfs3_rename_object(v, s->path, newpath, error)) return false;
            snprintf(s->path, sizeof(s->path), "%s", newpath); c->rename_move++;
            break;
        case 5:
            if (!pfs3_set_comment(v, s->path, (rng64() & 1u) ? "stress-note" : "", error)) return false;
            c->comment++;
            break;
        case 6:
            if (!pfs3_set_protection(v, s->path, (uint8_t)rng64(), error)) return false;
            c->protect++;
            break;
        case 7:
            if (trace) fprintf(stderr, "  remove %s\n", s->path);
            if (!pfs3_remove_object(v, s->path, false, error)) return false;
            free(s->data); memset(s, 0, sizeof(*s)); c->remove++;
            break;
        default: {
            char temp[64];
            snprintf(temp, sizeof(temp), "/D%u/T%08" PRIx32, rnd(DIR_COUNT), (uint32_t)rng64());
            if (!pfs3_make_directory(v, temp, error) ||
                !pfs3_remove_object(v, temp, false, error)) return false;
            c->mkdir_rmdir++;
            break;
        }
    }
    return true;
}

static void write_summary(const char *path, const char *status, uint64_t operations,
                          uint64_t seed, double elapsed, const struct counters *c,
                          const char *detail)
{
    FILE *fp = path ? fopen(path, "w") : NULL;
    FILE *out = fp ? fp : stdout;
    fprintf(out, "status=%s\noperations=%" PRIu64 "\nseed=%" PRIu64 "\nelapsed_seconds=%.1f\n",
            status, operations, seed, elapsed);
    fprintf(out, "cycles=%" PRIu64 " create=%" PRIu64 " overwrite=%" PRIu64
                 " append=%" PRIu64 " truncate=%" PRIu64 " rename_move=%" PRIu64
                 " remove=%" PRIu64 " comment=%" PRIu64 " protect=%" PRIu64
                 " mkdir_rmdir=%" PRIu64 " verify=%" PRIu64 "\n",
            c->cycles, c->create, c->overwrite, c->append, c->truncate,
            c->rename_move, c->remove, c->comment, c->protect, c->mkdir_rmdir, c->verify);
    if (detail) fprintf(out, "detail=%s\n", detail);
    if (fp) fclose(fp);
}

static void usage(const char *prog)
{
    fprintf(stderr,
        "Usage: %s [--image PATH] [--hours N | --operations N] [--seed N]\n"
        "          [--size-mb N] [--ops-per-second N] [--summary PATH]\n"
        "          [--allow-disk-image] [--keep-image]\n\n"
        "Default image: /dev/shm/pfs3-lab.img (RAM-backed on Linux).\n",
        prog);
}

int main(int argc, char **argv)
{
    const char *image_path = "/dev/shm/pfs3-lab.img";
    const char *summary_path = NULL;
    uint64_t operations_limit = 10000, seed = (uint64_t)time(NULL);
    double hours = 0.0;
    unsigned size_mb = 32, ops_per_second = 20;
    bool allow_disk = false, keep_image = false;
    struct pfs3_image image = {0};
    struct pfs3_volume volume;
    struct pfs3_error error = {{0}};
    struct slot slots[SLOT_COUNT] = {{0}};
    struct counters counters = {0};
    uint64_t operations = 0;
    double started, deadline = 0;
    int i, rc = 1;

    for (i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--image") == 0 && i + 1 < argc) image_path = argv[++i];
        else if (strcmp(argv[i], "--hours") == 0 && i + 1 < argc) { hours = strtod(argv[++i], NULL); operations_limit = UINT64_MAX; }
        else if (strcmp(argv[i], "--operations") == 0 && i + 1 < argc) operations_limit = strtoull(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "--seed") == 0 && i + 1 < argc) seed = strtoull(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "--size-mb") == 0 && i + 1 < argc) size_mb = (unsigned)strtoul(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "--ops-per-second") == 0 && i + 1 < argc) ops_per_second = (unsigned)strtoul(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "--summary") == 0 && i + 1 < argc) summary_path = argv[++i];
        else if (strcmp(argv[i], "--allow-disk-image") == 0) allow_disk = true;
        else if (strcmp(argv[i], "--keep-image") == 0) keep_image = true;
        else { usage(argv[0]); return 2; }
    }
    if (size_mb < 8 || size_mb > 64 || hours < 0 || ops_per_second > 1000) {
        usage(argv[0]); return 2;
    }
    if (strncmp(image_path, "/dev/", 5) == 0 && strncmp(image_path, "/dev/shm/", 9) != 0) {
        fprintf(stderr, "Refusing device path: %s\n", image_path); return 2;
    }
    if (strncmp(image_path, "/dev/shm/", 9) != 0 && !allow_disk) {
        fprintf(stderr, "Refusing SSD-backed stress image without --allow-disk-image. Use /dev/shm.\n");
        return 2;
    }
    rng_state = seed ? seed : UINT64_C(0x9e3779b97f4a7c15);
    signal(SIGINT, on_signal); signal(SIGTERM, on_signal);
    started = monotonic_seconds();
    if (hours > 0) deadline = started + hours * 3600.0;

    if (!pfs3_lab_format(image_path, (uint64_t)size_mb * 1024u * 1024u, "PFS3LAB", &error) ||
        !open_lab(image_path, &image, &volume, &error) ||
        !staged_test(&volume, &error) ||
        !fresh_cycle(image_path, (uint64_t)size_mb * 1024u * 1024u,
                     &image, &volume, slots, &error)) {
        die_error("initial staged test", &error, operations);
        write_summary(summary_path, "FAIL", operations, seed, monotonic_seconds() - started,
                      &counters, error.message);
        goto out;
    }
    counters.cycles = 1;
    fprintf(stdout, "PASS: staged file-operation test. Starting stress seed=%" PRIu64 " image=%s\n",
            seed, image_path);

    while (!stop_requested && operations < operations_limit &&
           (deadline == 0.0 || monotonic_seconds() < deadline)) {
        int temp;
        if (!random_operation(&volume, slots, &counters, &error)) {
            die_error("random operation", &error, operations);
            write_summary(summary_path, "FAIL", operations, seed, monotonic_seconds() - started,
                          &counters, error.message);
            goto out;
        }
        operations++;
        if (operations % 100u == 0) {
            if (!pfs3_sync(&volume, &error) || !check_all(&volume, slots, &error)) {
                die_error("checkpoint verification", &error, operations);
                write_summary(summary_path, "FAIL", operations, seed, monotonic_seconds() - started,
                              &counters, error.message);
                goto out;
            }
            counters.verify++;
        }
        if (operations % 5000u == 0) {
            if (!fresh_cycle(image_path, (uint64_t)size_mb * 1024u * 1024u,
                             &image, &volume, slots, &error)) {
                die_error("fresh-cycle format", &error, operations);
                write_summary(summary_path, "FAIL", operations, seed,
                              monotonic_seconds() - started, &counters, error.message);
                goto out;
            }
            counters.cycles++;
        }
        if (operations % 1000u == 0) {
            temp = pi_temp_millic();
            fprintf(stdout, "PASS operations=%" PRIu64 " cycles=%" PRIu64,
                    operations, counters.cycles);
            if (temp > 0) fprintf(stdout, " temp=%.1fC", temp / 1000.0);
            fputc('\n', stdout); fflush(stdout);
            if (temp >= 80000) { fprintf(stdout, "Cooling pause: Pi >=80C\n"); sleep_ms(30000); }
        }
        if (ops_per_second) sleep_ms(1000u / ops_per_second);
    }

    if (!pfs3_sync(&volume, &error) || !check_all(&volume, slots, &error)) {
        die_error("final verification", &error, operations);
        write_summary(summary_path, "FAIL", operations, seed,
                      monotonic_seconds() - started, &counters, error.message);
        goto out;
    }
    counters.verify++;
    write_summary(summary_path, stop_requested ? "INTERRUPTED_PASS" : "PASS", operations,
                  seed, monotonic_seconds() - started, &counters, NULL);
    fprintf(stdout, "PASS: %" PRIu64 " operations completed successfully.\n", operations);
    rc = 0;
out:
    pfs3_image_close(&image);
    clear_slots(slots);
    if (!keep_image) unlink(image_path);
    return rc;
}
