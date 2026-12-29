#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>

#define VERSION "0.15.0"
#define ID_RDSK 0x5244534bu
#define ID_PART 0x50415254u
#define ID_PFS1 0x50465301u
#define ID_PFS2 0x50465302u
#define ID_PFS3 0x50465303u
#define ID_DBLK 0x4442u
#define ID_ABLK 0x4142u
#define ID_IBLK 0x4942u
#define ID_SBLK 0x5342u
#define ID_EXT 0x4558u
#define ID_BMBLK 0x424du
#define ID_BMIBLK 0x4d49u
#define ROOT_BLOCK 2u
#define ROOT_ANODE 5u
#define MAX_PARTITIONS 128u
#define MAX_NAME 108u
#define MAX_DEPTH 1024u
#define MAX_CHAIN_STEPS 1000000u
#define MAX_RESERVED_BYTES (16u * 1024u * 1024u)
#define DIR_HEADER_SIZE 20u
#define INDEX_HEADER_SIZE 4u
#define INDEX_ITEM_SIZE 8u
#define INDEX_EPOCH_OFFSET 340u
#define IXT_LEAF 0xfffdu
#define IXT_ROOT 0xfffeu
#define IXT_INDEX 0xffffu

#define MODE_HARDDISK        0x00000001u
#define MODE_SPLIT_ANODES    0x00000002u
#define MODE_DIR_EXTENSION   0x00000004u
#define MODE_DELDIR          0x00000008u
#define MODE_SIZEFIELD       0x00000010u
#define MODE_EXTENSION       0x00000020u
#define MODE_DATESTAMP       0x00000040u
#define MODE_SUPERINDEX      0x00000080u
#define MODE_SUPERDELDIR     0x00000100u
#define MODE_EXTROVING       0x00000200u
#define MODE_LONGFN          0x00000400u
#define MODE_LARGEFILE       0x00000800u
#define MODE_STORED_GEOM     0x00001000u
#define MODE_INDEXING        0x00002000u
#define MODE_KNOWN           0x00003fffu

struct options {
    const char *image;
    bool raw;
    bool offset_set;
    uint64_t offset;
    bool block_size_set;
    uint32_t block_size;
    bool partition_set;
    unsigned partition;
    const char *partition_name;
    bool metadata_only;
    bool verbose;
};

struct partition {
    unsigned index;
    char name[32];
    uint32_t dostype;
    uint32_t block_size;
    uint32_t sector_size;
    uint64_t offset;
    uint64_t size;
};

struct u32set {
    uint32_t *keys;
    uint8_t *used;
    size_t capacity;
    size_t count;
};

struct anode_map {
    uint32_t sequence;
    uint32_t block;
};

struct extent {
    uint32_t start;
    uint32_t count;
    uint32_t anode;
};

struct name_list {
    char **items;
    size_t count;
    size_t capacity;
};

struct directory_block {
    uint32_t anode;
    uint32_t block;
    uint32_t datestamp;
    uint32_t first_hash;
    uint32_t last_hash;
    uint16_t tag;
    bool has_entries;
    bool hashes_ordered;
    bool indexed;
};

struct directory_index {
    struct directory_block *blocks;
    size_t count;
    size_t capacity;
    uint32_t anchor;
};

struct checker {
    FILE *fp;
    uint64_t image_size;
    struct partition part;
    uint32_t fs_block_size;
    uint32_t disk_type;
    uint32_t mode;
    uint32_t root_datestamp;
    uint32_t index_epoch;
    uint32_t first_reserved;
    uint32_t last_reserved;
    uint32_t reserved_free;
    uint32_t blocks_free;
    uint32_t always_free;
    uint32_t disksize_blocks;
    uint32_t extension_block;
    uint32_t reserved_block_size;
    uint32_t root_cluster_blocks;
    uint32_t reserved_cluster;
    uint32_t reserved_count;
    uint32_t anodes_per_block;
    uint32_t indexes_per_block;
    uint64_t data_blocks;
    char volume_name[32];
    uint8_t *root;
    size_t root_bytes;
    uint8_t *reserved_reachable;
    struct anode_map *anode_maps;
    size_t anode_map_count;
    size_t anode_map_capacity;
    struct u32set allocated_anodes;
    struct u32set reachable_anodes;
    struct u32set visited_directories;
    struct u32set linked_directories;
    struct extent *extents;
    size_t extent_count;
    size_t extent_capacity;
    uint64_t files;
    uint64_t directories;
    uint64_t links;
    uint64_t entries;
    uint64_t file_bytes;
    uint64_t data_bytes_read;
    unsigned errors;
    unsigned warnings;
    unsigned diagnostics_printed;
    bool diagnostics_notice;
    bool unsupported;
    bool metadata_only;
    bool verbose;
};

static uint16_t be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static bool power_of_two(uint32_t value)
{
    return value && !(value & (value - 1u));
}

static bool add_u64(uint64_t a, uint64_t b, uint64_t *out)
{
    if (UINT64_MAX - a < b) return false;
    *out = a + b;
    return true;
}

static bool mul_u64(uint64_t a, uint64_t b, uint64_t *out)
{
    if (a && b > UINT64_MAX / a) return false;
    *out = a * b;
    return true;
}

static void issue(struct checker *c, const char *level, const char *message)
{
    if (!strcmp(level, "ERROR")) c->errors++;
    else if (!strcmp(level, "WARNING")) c->warnings++;
    if (c->diagnostics_printed < 100u) {
        fprintf(stderr, "%s: %s\n", level, message);
        c->diagnostics_printed++;
    } else if (!c->diagnostics_notice) {
        fprintf(stderr, "NOTICE: further diagnostics suppressed after 100 messages\n");
        c->diagnostics_notice = true;
    }
}

static void errorf(struct checker *c, const char *fmt, ...)
{
    char message[768];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(message, sizeof(message), fmt, ap);
    va_end(ap);
    issue(c, "ERROR", message);
}

static void unsupportedf(struct checker *c, const char *fmt, ...)
{
    char message[768];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(message, sizeof(message), fmt, ap);
    va_end(ap);
    fprintf(stderr, "UNSUPPORTED: %s\n", message);
    c->unsupported = true;
}

static bool read_at(struct checker *c, uint64_t offset, void *buffer, size_t length)
{
    uint64_t end;
    if (!add_u64(offset, length, &end) || end > c->image_size || offset > INT64_MAX) {
        errorf(c, "read outside image at offset=%" PRIu64 " length=%zu", offset, length);
        return false;
    }
    if (fseeko(c->fp, (off_t)offset, SEEK_SET) != 0 ||
        fread(buffer, 1u, length, c->fp) != length) {
        errorf(c, "cannot read image at offset=%" PRIu64 ": %s", offset,
               ferror(c->fp) ? strerror(errno) : "unexpected end of file");
        return false;
    }
    return true;
}

static bool part_read(struct checker *c, uint64_t relative, void *buffer, size_t length)
{
    uint64_t absolute;
    if (relative > c->part.size || length > c->part.size - relative ||
        !add_u64(c->part.offset, relative, &absolute)) {
        errorf(c, "read outside selected partition at offset=%" PRIu64 " length=%zu",
               relative, length);
        return false;
    }
    return read_at(c, absolute, buffer, length);
}

static bool fs_read(struct checker *c, uint32_t block, uint32_t count,
                    void *buffer, size_t buffer_size)
{
    uint64_t offset, length;
    if (!mul_u64(block, c->fs_block_size, &offset) ||
        !mul_u64(count, c->fs_block_size, &length) || length != buffer_size) {
        errorf(c, "filesystem block read overflow at block %" PRIu32, block);
        return false;
    }
    return part_read(c, offset, buffer, buffer_size);
}

static bool reserved_read(struct checker *c, uint32_t block, uint8_t *buffer)
{
    return fs_read(c, block, c->reserved_cluster, buffer, c->reserved_block_size);
}

static bool checksum_valid(const uint8_t *block, size_t block_size)
{
    uint32_t count, sum = 0;
    size_t i;
    if (block_size < 12u) return false;
    count = be32(block + 4u);
    if (count < 3u || (uint64_t)count * 4u > block_size) return false;
    for (i = 0; i < count; ++i) sum += be32(block + i * 4u);
    return sum == 0u;
}

static void read_bstr(const uint8_t *source, size_t source_size,
                      char *destination, size_t destination_size)
{
    size_t length = source_size ? source[0] : 0u;
    if (length >= source_size) length = source_size - 1u;
    if (length >= destination_size) length = destination_size - 1u;
    memcpy(destination, source + 1u, length);
    destination[length] = '\0';
}

static uint32_t hash_u32(uint32_t value)
{
    value ^= value >> 16;
    value *= 0x7feb352du;
    value ^= value >> 15;
    value *= 0x846ca68bu;
    value ^= value >> 16;
    return value;
}

static void set_destroy(struct u32set *set)
{
    free(set->keys);
    free(set->used);
    memset(set, 0, sizeof(*set));
}

static bool set_rehash(struct checker *c, struct u32set *set, size_t capacity)
{
    uint32_t *keys = calloc(capacity, sizeof(*keys));
    uint8_t *used = calloc(capacity, sizeof(*used));
    size_t i;
    if (!keys || !used) {
        free(keys);
        free(used);
        errorf(c, "out of memory growing checker set");
        return false;
    }
    for (i = 0; i < set->capacity; ++i) {
        if (set->used[i]) {
            size_t slot = hash_u32(set->keys[i]) & (capacity - 1u);
            while (used[slot]) slot = (slot + 1u) & (capacity - 1u);
            used[slot] = 1u;
            keys[slot] = set->keys[i];
        }
    }
    free(set->keys);
    free(set->used);
    set->keys = keys;
    set->used = used;
    set->capacity = capacity;
    return true;
}

static bool set_add(struct checker *c, struct u32set *set, uint32_t value, bool *already)
{
    size_t slot;
    if (!set->capacity && !set_rehash(c, set, 1024u)) return false;
    if ((set->count + 1u) * 10u >= set->capacity * 7u) {
        if (set->capacity > SIZE_MAX / 2u || !set_rehash(c, set, set->capacity * 2u))
            return false;
    }
    slot = hash_u32(value) & (set->capacity - 1u);
    while (set->used[slot]) {
        if (set->keys[slot] == value) {
            *already = true;
            return true;
        }
        slot = (slot + 1u) & (set->capacity - 1u);
    }
    set->used[slot] = 1u;
    set->keys[slot] = value;
    set->count++;
    *already = false;
    return true;
}

static bool set_contains(const struct u32set *set, uint32_t value)
{
    size_t slot;
    if (!set->capacity) return false;
    slot = hash_u32(value) & (set->capacity - 1u);
    while (set->used[slot]) {
        if (set->keys[slot] == value) return true;
        slot = (slot + 1u) & (set->capacity - 1u);
    }
    return false;
}

static bool parse_u64(const char *text, uint64_t *value)
{
    char *end;
    unsigned long long parsed;
    errno = 0;
    parsed = strtoull(text, &end, 0);
    if (errno || !text[0] || *end) return false;
    *value = (uint64_t)parsed;
    return true;
}

static bool parse_u32(const char *text, uint32_t *value)
{
    uint64_t parsed;
    if (!parse_u64(text, &parsed) || parsed > UINT32_MAX) return false;
    *value = (uint32_t)parsed;
    return true;
}

static void usage(FILE *stream)
{
    fprintf(stream,
        "Usage: pfs3check [options] IMAGE\n"
        "\n"
        "Read-only structural checker for Amiga PFS3 images.\n"
        "\n"
        "  --partition N          select 1-based RDB partition\n"
        "  --partition-name NAME  select RDB partition by device name\n"
        "  --raw                  treat IMAGE as a raw PFS3 partition\n"
        "  --offset BYTES         raw partition offset (decimal or 0x...)\n"
        "  --block-size BYTES     filesystem block size\n"
        "  --metadata-only        do not read all referenced file data\n"
        "  --verbose              print additional progress details\n"
        "  --help                  show this help\n"
        "  --version               show version\n"
        "\n"
        "Exit status: 0 clean, 1 corruption found, 2 usage/I/O/unsupported.\n");
}

static int parse_options(int argc, char **argv, struct options *options)
{
    int i;
    memset(options, 0, sizeof(*options));
    for (i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        if (!strcmp(arg, "--help")) {
            usage(stdout);
            exit(0);
        } else if (!strcmp(arg, "--version")) {
            printf("pfs3check %s\n", VERSION);
            exit(0);
        } else if (!strcmp(arg, "--raw")) {
            options->raw = true;
        } else if (!strcmp(arg, "--metadata-only")) {
            options->metadata_only = true;
        } else if (!strcmp(arg, "--verbose")) {
            options->verbose = true;
        } else if (!strcmp(arg, "--offset")) {
            if (++i >= argc || !parse_u64(argv[i], &options->offset)) return 2;
            options->offset_set = true;
            options->raw = true;
        } else if (!strcmp(arg, "--block-size")) {
            if (++i >= argc || !parse_u32(argv[i], &options->block_size)) return 2;
            options->block_size_set = true;
        } else if (!strcmp(arg, "--partition")) {
            uint32_t value;
            if (++i >= argc || !parse_u32(argv[i], &value) || !value) return 2;
            options->partition = value;
            options->partition_set = true;
        } else if (!strcmp(arg, "--partition-name")) {
            if (++i >= argc || !argv[i][0]) return 2;
            options->partition_name = argv[i];
        } else if (arg[0] == '-') {
            fprintf(stderr, "unknown option: %s\n", arg);
            return 2;
        } else if (options->image) {
            fprintf(stderr, "only one image may be checked\n");
            return 2;
        } else {
            options->image = arg;
        }
    }
    if (!options->image || (options->partition_set && options->partition_name) ||
        (options->raw && (options->partition_set || options->partition_name))) return 2;
    return 0;
}

static bool pfs_dostype(uint32_t value)
{
    uint32_t prefix = value & 0xffffff00u;
    return prefix == 0x50465300u || prefix == 0x50445300u;
}

static int scan_rdb(struct checker *c, struct partition parts[MAX_PARTITIONS])
{
    uint8_t probe[512];
    uint8_t *rdb = NULL, *part = NULL;
    uint32_t rdb_size = 0u, part_block = 0u, seen[MAX_PARTITIONS];
    uint64_t rdb_offset = 0u;
    size_t seen_count = 0u, count = 0u;
    unsigned scan;

    for (scan = 0u; scan < 16u; ++scan) {
        uint64_t offset = (uint64_t)scan * 512u;
        if (offset + sizeof(probe) > c->image_size) break;
        if (!read_at(c, offset, probe, sizeof(probe))) return -1;
        if (be32(probe) == ID_RDSK) {
            rdb_size = be32(probe + 16u);
            rdb_offset = offset;
            break;
        }
    }
    if (!rdb_size) return 0;
    if (!power_of_two(rdb_size) || rdb_size < 512u || rdb_size > 65536u) {
        errorf(c, "RDB reports invalid block size %" PRIu32, rdb_size);
        return -1;
    }
    rdb = malloc(rdb_size);
    part = malloc(rdb_size);
    if (!rdb || !part) {
        free(rdb);
        free(part);
        errorf(c, "out of memory reading RDB");
        return -1;
    }
    if (!read_at(c, rdb_offset, rdb, rdb_size) || !checksum_valid(rdb, rdb_size)) {
        if (!c->errors) errorf(c, "RDB checksum is invalid");
        free(rdb);
        free(part);
        return -1;
    }
    part_block = be32(rdb + 28u);
    while (part_block && part_block != 0xffffffffu) {
        uint64_t offset;
        uint32_t env[17], surfaces, sectors, low, high, next;
        uint64_t cylinder, start_blocks, blocks, start_bytes, size_bytes;
        size_t i;
        if (seen_count == MAX_PARTITIONS) {
            errorf(c, "RDB partition chain is too long");
            goto fail;
        }
        for (i = 0u; i < seen_count; ++i) {
            if (seen[i] == part_block) {
                errorf(c, "loop in RDB partition chain at block %" PRIu32, part_block);
                goto fail;
            }
        }
        seen[seen_count++] = part_block;
        if (!mul_u64(part_block, rdb_size, &offset) ||
            offset > c->image_size || rdb_size > c->image_size - offset ||
            !read_at(c, offset, part, rdb_size)) goto fail;
        if (be32(part) != ID_PART) {
            errorf(c, "RDB partition chain points to non-PART block %" PRIu32, part_block);
            goto fail;
        }
        if (!checksum_valid(part, rdb_size)) {
            errorf(c, "PART block %" PRIu32 " checksum is invalid", part_block);
            goto fail;
        }
        next = be32(part + 16u);
        for (i = 0u; i < 17u; ++i) env[i] = be32(part + 128u + i * 4u);
        surfaces = env[3];
        sectors = env[5];
        low = env[9];
        high = env[10];
        if (!surfaces || !sectors || high < low ||
            !mul_u64(surfaces, sectors, &cylinder) ||
            !mul_u64(low, cylinder, &start_blocks) ||
            !mul_u64((uint64_t)high - low + 1u, cylinder, &blocks) ||
            !mul_u64(start_blocks, rdb_size, &start_bytes) ||
            !mul_u64(blocks, rdb_size, &size_bytes) ||
            start_bytes > c->image_size || size_bytes > c->image_size - start_bytes) {
            errorf(c, "partition %zu has invalid or out-of-image geometry", count + 1u);
            goto fail;
        }
        memset(&parts[count], 0, sizeof(parts[count]));
        parts[count].index = (unsigned)count + 1u;
        read_bstr(part + 36u, 32u, parts[count].name, sizeof(parts[count].name));
        parts[count].dostype = env[16];
        /* PART geometry is in physical sectors. Only filesystem addresses
         * use the logical sector grouping from the DosEnvec. */
        uint32_t group = env[4] ? env[4] : 1u;
        parts[count].sector_size = rdb_size;
        parts[count].block_size = env[1] == rdb_size / 4u &&
                                  power_of_two(group) && group <= 4096u / rdb_size
                                ? rdb_size * group : 0u;
        parts[count].offset = start_bytes;
        parts[count].size = size_bytes;
        ++count;
        part_block = next;
    }
    free(rdb);
    free(part);
    return (int)count;
fail:
    free(rdb);
    free(part);
    return -1;
}

static bool root_candidate(struct checker *c, uint64_t offset, uint64_t size,
                           uint32_t block_size)
{
    uint8_t boot[4], root[512];
    uint64_t root_offset;
    uint32_t boot_id, root_id;
    uint16_t reserved_size, root_cluster;
    unsigned before = c->errors;
    if (!power_of_two(block_size) || block_size < 512u || block_size > 65536u ||
        size < (uint64_t)block_size * 3u || offset > c->image_size ||
        size > c->image_size - offset ||
        !add_u64(offset, (uint64_t)ROOT_BLOCK * block_size, &root_offset) ||
        !read_at(c, offset, boot, sizeof(boot)) ||
        !read_at(c, root_offset, root, sizeof(root))) {
        c->errors = before;
        return false;
    }
    boot_id = be32(boot);
    root_id = be32(root);
    reserved_size = be16(root + 64u);
    root_cluster = be16(root + 66u);
    if ((boot_id != ID_PFS1 && boot_id != ID_PFS2 && boot_id != ID_PFS3) ||
        (root_id != ID_PFS1 && root_id != ID_PFS2 && root_id != ID_PFS3) ||
        !power_of_two(reserved_size) || reserved_size < 512u ||
        reserved_size % block_size || !root_cluster || root_cluster > 521u) {
        c->errors = before;
        return false;
    }
    return true;
}

static bool select_partition(struct checker *c, const struct options *options)
{
    static const uint32_t guesses[] = {512u, 1024u, 2048u, 4096u};
    struct partition parts[MAX_PARTITIONS];
    int count, selected = -1, pfs_count = 0, sole_pfs = -1;
    size_t i;
    memset(&c->part, 0, sizeof(c->part));
    if (options->raw) {
        c->part.offset = options->offset_set ? options->offset : 0u;
        if (c->part.offset >= c->image_size) {
            errorf(c, "raw partition offset lies outside image");
            return false;
        }
        c->part.size = c->image_size - c->part.offset;
        snprintf(c->part.name, sizeof(c->part.name), "raw");
        if (options->block_size_set) {
            c->part.block_size = options->block_size;
            if (!root_candidate(c, c->part.offset, c->part.size, c->part.block_size)) {
                errorf(c, "no PFS3 root found with block size %" PRIu32,
                       c->part.block_size);
                return false;
            }
        } else {
            for (i = 0u; i < sizeof(guesses) / sizeof(guesses[0]); ++i) {
                if (root_candidate(c, c->part.offset, c->part.size, guesses[i])) {
                    c->part.block_size = guesses[i];
                    break;
                }
            }
            if (!c->part.block_size) {
                errorf(c, "no raw PFS3 root found; specify --offset and --block-size");
                return false;
            }
        }
        return true;
    }
    count = scan_rdb(c, parts);
    if (count < 0) return false;
    if (!count) {
        struct options raw = *options;
        raw.raw = true;
        return select_partition(c, &raw);
    }
    if (options->partition_set) {
        if (options->partition > (unsigned)count) {
            errorf(c, "partition %u does not exist; image has %d", options->partition, count);
            return false;
        }
        selected = (int)options->partition - 1;
    } else if (options->partition_name) {
        int n;
        for (n = 0; n < count; ++n) {
            if (!strcasecmp(parts[n].name, options->partition_name)) selected = n;
        }
        if (selected < 0) {
            errorf(c, "no RDB partition named '%s'", options->partition_name);
            return false;
        }
    } else {
        int n;
        for (n = 0; n < count; ++n) {
            if (pfs_dostype(parts[n].dostype)) {
                ++pfs_count;
                sole_pfs = n;
            }
        }
        if (pfs_count == 1) selected = sole_pfs;
        else if (!pfs_count && count == 1) selected = 0;
        else {
            errorf(c, "image has %d partitions (%d PFS-labelled); select one", count, pfs_count);
            return false;
        }
    }
    c->part = parts[selected];
    if (!c->part.block_size) {
        errorf(c, "invalid DosEnvec sector size or sectors per block");
        return false;
    }
    if (options->block_size_set) c->part.block_size = options->block_size;
    else if (c->part.block_size > c->part.sector_size &&
             !root_candidate(c, c->part.offset, c->part.size, c->part.block_size) &&
             root_candidate(c, c->part.offset, c->part.size, c->part.sector_size)) {
        /* Pre-v20 volumes could ignore SectorPerBlock. */
        c->part.block_size = c->part.sector_size;
    }
    if (!root_candidate(c, c->part.offset, c->part.size, c->part.block_size)) {
        errorf(c, "selected partition does not contain a recognised PFS3 root");
        return false;
    }
    return true;
}

static bool reserved_index(struct checker *c, uint32_t block, uint32_t *index)
{
    uint32_t relative;
    if (block < c->first_reserved || block > c->last_reserved) return false;
    relative = block - c->first_reserved;
    if (relative % c->reserved_cluster) return false;
    *index = relative / c->reserved_cluster;
    return *index < c->reserved_count;
}

static bool mark_reserved(struct checker *c, uint32_t block, const char *role,
                          bool allow_existing)
{
    uint32_t index;
    if (!reserved_index(c, block, &index)) {
        errorf(c, "%s block %" PRIu32 " is outside/aligned incorrectly in reserved area",
               role, block);
        return false;
    }
    if (c->reserved_reachable[index] && !allow_existing) {
        errorf(c, "%s block %" PRIu32 " has a duplicate metadata reference", role, block);
        return false;
    }
    c->reserved_reachable[index] = 1u;
    return true;
}

static bool add_anode_map(struct checker *c, uint32_t sequence, uint32_t block)
{
    size_t i;
    uint8_t *buffer;
    for (i = 0u; i < c->anode_map_count; ++i) {
        if (c->anode_maps[i].sequence == sequence) {
            errorf(c, "anode sequence %" PRIu32 " is referenced more than once", sequence);
            return false;
        }
    }
    if (c->anode_map_count == c->anode_map_capacity) {
        size_t capacity = c->anode_map_capacity ? c->anode_map_capacity * 2u : 128u;
        struct anode_map *next;
        if (capacity < c->anode_map_capacity || capacity > SIZE_MAX / sizeof(*next)) {
            errorf(c, "too many anode block mappings");
            return false;
        }
        next = realloc(c->anode_maps, capacity * sizeof(*next));
        if (!next) {
            errorf(c, "out of memory recording anode maps");
            return false;
        }
        c->anode_maps = next;
        c->anode_map_capacity = capacity;
    }
    c->anode_maps[c->anode_map_count].sequence = sequence;
    c->anode_maps[c->anode_map_count].block = block;
    c->anode_map_count++;

    buffer = malloc(c->reserved_block_size);
    if (!buffer) {
        errorf(c, "out of memory scanning anode block");
        return false;
    }
    if (!reserved_read(c, block, buffer)) {
        free(buffer);
        return false;
    }
    if (be16(buffer) != ID_ABLK) {
        errorf(c, "block %" PRIu32 " has ID 0x%04x instead of AB", block, be16(buffer));
        free(buffer);
        return false;
    }
    for (i = 0u; i < c->anodes_per_block; ++i) {
        size_t offset = 16u + i * 12u;
        uint32_t number;
        bool already;
        if (!be32(buffer + offset) && !be32(buffer + offset + 4u) &&
            !be32(buffer + offset + 8u)) continue;
        number = (c->mode & MODE_SPLIT_ANODES)
               ? (sequence << 16) | (uint32_t)i
               : sequence * c->anodes_per_block + (uint32_t)i;
        if (!set_add(c, &c->allocated_anodes, number, &already)) {
            free(buffer);
            return false;
        }
        if (already) errorf(c, "anode %" PRIu32 " appears in multiple blocks", number);
    }
    free(buffer);
    return true;
}

static bool scan_index_block(struct checker *c, uint32_t index_sequence,
                             uint32_t block)
{
    uint8_t *buffer = malloc(c->reserved_block_size);
    uint32_t slot;
    if (!buffer) {
        errorf(c, "out of memory scanning index block");
        return false;
    }
    if (!mark_reserved(c, block, "anode index", false) ||
        !reserved_read(c, block, buffer)) {
        free(buffer);
        return false;
    }
    if (be16(buffer) != ID_IBLK) {
        errorf(c, "block %" PRIu32 " has ID 0x%04x instead of IB", block, be16(buffer));
        free(buffer);
        return false;
    }
    for (slot = 0u; slot < c->indexes_per_block; ++slot) {
        uint32_t anode_block = be32(buffer + 12u + (size_t)slot * 4u);
        uint64_t sequence64;
        if (!anode_block) continue;
        sequence64 = (uint64_t)index_sequence * c->indexes_per_block + slot;
        if (sequence64 > UINT32_MAX ||
            !mark_reserved(c, anode_block, "anode", false) ||
            !add_anode_map(c, (uint32_t)sequence64, anode_block)) {
            free(buffer);
            return false;
        }
    }
    free(buffer);
    return true;
}

static bool scan_anode_metadata(struct checker *c)
{
    uint32_t i;
    if (c->mode & MODE_EXTENSION) {
        uint8_t *extension = malloc(c->reserved_block_size);
        if (!extension) {
            errorf(c, "out of memory reading root extension");
            return false;
        }
        if (!(c->mode & MODE_EXTENSION) || !c->extension_block ||
            !mark_reserved(c, c->extension_block, "root extension", false) ||
            !reserved_read(c, c->extension_block, extension)) {
            free(extension);
            return false;
        }
        if (be16(extension) != ID_EXT) {
            errorf(c, "root extension block has ID 0x%04x instead of EX", be16(extension));
            free(extension);
            return false;
        }
        if (c->mode & MODE_INDEXING) {
            c->index_epoch = be32(extension + INDEX_EPOCH_OFFSET);
            if (c->index_epoch > c->root_datestamp) {
                errorf(c, "directory index epoch is newer than the committed root");
                free(extension);
                return false;
            }
        }
        for (i = 0u; (c->mode & MODE_SUPERINDEX) && i < 16u; ++i) {
            uint32_t super_block = be32(extension + 64u + (size_t)i * 4u);
            uint8_t *super;
            uint32_t slot;
            if (!super_block) continue;
            super = malloc(c->reserved_block_size);
            if (!super) {
                free(extension);
                errorf(c, "out of memory reading super-index block");
                return false;
            }
            if (!mark_reserved(c, super_block, "super-index", false) ||
                !reserved_read(c, super_block, super)) {
                free(super);
                free(extension);
                return false;
            }
            if (be16(super) != ID_SBLK) {
                errorf(c, "block %" PRIu32 " has ID 0x%04x instead of SB",
                       super_block, be16(super));
                free(super);
                free(extension);
                return false;
            }
            for (slot = 0u; slot < c->indexes_per_block; ++slot) {
                uint32_t index_block = be32(super + 12u + (size_t)slot * 4u);
                uint64_t sequence = (uint64_t)i * c->indexes_per_block + slot;
                if (!index_block) continue;
                if (sequence > UINT32_MAX ||
                    !scan_index_block(c, (uint32_t)sequence, index_block)) {
                    free(super);
                    free(extension);
                    return false;
                }
            }
            free(super);
        }
        free(extension);
    }
    if (!(c->mode & MODE_SUPERINDEX)) {
        for (i = 0u; i < 99u; ++i) {
            uint32_t index_block = be32(c->root + 116u + (size_t)i * 4u);
            if (index_block && !scan_index_block(c, i, index_block)) return false;
        }
    }
    return true;
}

static bool init_volume(struct checker *c)
{
    uint8_t root_header[512], boot[4];
    uint64_t root_relative, partition_blocks, span;
    uint32_t root_index;
    c->fs_block_size = c->part.block_size;
    if (!mul_u64(ROOT_BLOCK, c->fs_block_size, &root_relative) ||
        !part_read(c, 0u, boot, sizeof(boot)) ||
        !part_read(c, root_relative, root_header, sizeof(root_header))) return false;
    c->disk_type = be32(root_header);
    c->mode = be32(root_header + 4u);
    c->root_datestamp = be32(root_header + 8u);
    read_bstr(root_header + 20u, 32u, c->volume_name, sizeof(c->volume_name));
    c->last_reserved = be32(root_header + 52u);
    c->first_reserved = be32(root_header + 56u);
    c->reserved_free = be32(root_header + 60u);
    c->reserved_block_size = be16(root_header + 64u);
    c->root_cluster_blocks = be16(root_header + 66u);
    c->blocks_free = be32(root_header + 68u);
    c->always_free = be32(root_header + 72u);
    c->disksize_blocks = be32(root_header + 84u);
    c->extension_block = be32(root_header + 88u);

    if ((be32(boot) != ID_PFS1 && be32(boot) != c->disk_type) ||
        (c->disk_type != ID_PFS1 && c->disk_type != ID_PFS2 && c->disk_type != ID_PFS3)) {
        errorf(c, "boot/root PFS identifiers are invalid or disagree");
        return false;
    }
    if ((c->disk_type == ID_PFS3) != !!(c->mode & MODE_INDEXING)) {
        errorf(c, "indexed root identifier and MODE_INDEXING disagree");
        return false;
    }
    if (!(c->mode & MODE_HARDDISK) ||
        (c->disk_type == ID_PFS1 && (c->reserved_block_size > 1024u ||
                                     (c->mode & MODE_LARGEFILE))) ||
        ((c->mode & MODE_LARGEFILE) && !(c->mode & MODE_DIR_EXTENSION)) ||
        ((c->mode & (MODE_SUPERINDEX | MODE_STORED_GEOM | MODE_INDEXING)) &&
         (!(c->mode & MODE_EXTENSION) || !c->extension_block))) {
        errorf(c, "inconsistent PFS root format, modes or extension");
        return false;
    }
    if (c->mode & ~MODE_KNOWN) {
        unsupportedf(c, "root enables unknown mode bits 0x%08" PRIx32,
                     c->mode & ~MODE_KNOWN);
        return false;
    }
    if (c->mode & (MODE_DELDIR | MODE_SUPERDELDIR)) {
        unsupportedf(c, "deleted-directory modes are not yet covered by pfs3check %s",
                     VERSION);
        return false;
    }
    if (!power_of_two(c->reserved_block_size) || c->reserved_block_size < 512u ||
        c->reserved_block_size > 4096u ||
        c->reserved_block_size % c->fs_block_size || !c->root_cluster_blocks ||
        !mul_u64(c->root_cluster_blocks, c->fs_block_size, &span) ||
        span < 524u || span > MAX_RESERVED_BYTES) {
        errorf(c, "invalid root/reserved block geometry");
        return false;
    }
    c->root_bytes = (size_t)span;
    c->reserved_cluster = c->reserved_block_size / c->fs_block_size;
    if (c->last_reserved < c->first_reserved || !c->reserved_cluster ||
        ((uint64_t)c->last_reserved - c->first_reserved + 1u) % c->reserved_cluster) {
        errorf(c, "reserved area is invalid or not cluster-aligned");
        return false;
    }
    c->reserved_count = (c->last_reserved - c->first_reserved + 1u) /
                        c->reserved_cluster;
    partition_blocks = c->part.size / c->fs_block_size;
    /* disksize (unlike the bitmap) counts physical sectors. For raw
     * volumes use the saved geometry, never guess a ratio from file size. */
    if (c->mode & MODE_STORED_GEOM) {
        uint8_t ext[340];
        if (c->extension_block < c->first_reserved || c->extension_block > c->last_reserved ||
            !part_read(c, (uint64_t)c->extension_block * c->fs_block_size, ext, sizeof(ext)) ||
            be16(ext) != ID_EXT || be32(ext + 272u) < 10u) {
            errorf(c, "missing stored DosEnvec in root extension");
            return false;
        }
        uint32_t words = be32(ext + 276u), group = be32(ext + 288u);
        if (!group) group = 1u;
        if (words < 128u || words > 1024u || !power_of_two(words) ||
            (uint64_t)words * 4u * group != c->fs_block_size ||
            (c->part.sector_size && c->part.sector_size != words * 4u)) {
            errorf(c, "stored geometry disagrees with logical or physical block size");
            return false;
        }
        c->part.sector_size = words * 4u;
    }
    if (c->part.sector_size) {
        uint32_t group = c->fs_block_size / c->part.sector_size;
        if (!group || c->part.offset % c->fs_block_size ||
            (c->mode & MODE_SIZEFIELD &&
             (uint64_t)c->disksize_blocks * c->part.sector_size != c->part.size)) {
            errorf(c, "root physical sector count or alignment disagrees with partition");
            return false;
        }
        c->disksize_blocks /= group;
    }
    if (!c->disksize_blocks || c->last_reserved == UINT32_MAX ||
        c->disksize_blocks > partition_blocks ||
        c->disksize_blocks <= c->last_reserved + 1u) {
        errorf(c, "root disk size %" PRIu32 " is outside selected partition", c->disksize_blocks);
        return false;
    }
    c->data_blocks = (uint64_t)c->disksize_blocks - (c->last_reserved + 1u);
    c->anodes_per_block = (c->reserved_block_size - 16u) / 12u;
    c->indexes_per_block = (c->reserved_block_size - 12u) / 4u;
    if (!c->anodes_per_block || !c->indexes_per_block) {
        errorf(c, "reserved block is too small for PFS3 metadata");
        return false;
    }
    c->root = malloc(c->root_bytes);
    c->reserved_reachable = calloc(c->reserved_count, 1u);
    if (!c->root || !c->reserved_reachable) {
        errorf(c, "out of memory loading root metadata");
        return false;
    }
    if (!fs_read(c, ROOT_BLOCK, c->root_cluster_blocks, c->root, c->root_bytes)) return false;
    if (be16(c->root + 512u) != ID_BMBLK) {
        errorf(c, "root reserved bitmap has ID 0x%04x instead of BM",
               be16(c->root + 512u));
        return false;
    }
    if ((uint64_t)12u + ((uint64_t)c->reserved_count + 31u) / 32u * 4u >
        c->root_bytes - 512u) {
        errorf(c, "reserved bitmap cannot describe the reserved area");
        return false;
    }
    if (!reserved_index(c, ROOT_BLOCK, &root_index)) {
        errorf(c, "root block is not a reserved-cluster start");
        return false;
    }
    /* A large reserved bitmap continues across multiple clusters. */
    size_t occupied = (c->root_bytes + c->reserved_block_size - 1u) /
                      c->reserved_block_size;
    if (occupied > c->reserved_count - root_index) {
        errorf(c, "root cluster extends beyond reserved area");
        return false;
    }
    memset(c->reserved_reachable + root_index, 1, occupied);
    return true;
}

static bool get_anode(struct checker *c, uint32_t number,
                      uint32_t *clusters, uint32_t *block, uint32_t *next)
{
    uint32_t sequence, slot;
    uint8_t *buffer;
    size_t i, offset;
    if (c->mode & MODE_SPLIT_ANODES) {
        sequence = number >> 16;
        slot = number & 0xffffu;
    } else {
        sequence = number / c->anodes_per_block;
        slot = number % c->anodes_per_block;
    }
    if (slot >= c->anodes_per_block) {
        errorf(c, "anode %" PRIu32 " has an out-of-range slot", number);
        return false;
    }
    for (i = 0u; i < c->anode_map_count; ++i)
        if (c->anode_maps[i].sequence == sequence) break;
    if (i == c->anode_map_count) {
        errorf(c, "anode %" PRIu32 " refers to an unallocated anode block", number);
        return false;
    }
    buffer = malloc(c->reserved_block_size);
    if (!buffer) {
        errorf(c, "out of memory reading anode %" PRIu32, number);
        return false;
    }
    if (!reserved_read(c, c->anode_maps[i].block, buffer)) {
        free(buffer);
        return false;
    }
    if (be16(buffer) != ID_ABLK) {
        errorf(c, "anode block %" PRIu32 " has invalid ID", c->anode_maps[i].block);
        free(buffer);
        return false;
    }
    offset = 16u + (size_t)slot * 12u;
    *clusters = be32(buffer + offset);
    *block = be32(buffer + offset + 4u);
    *next = be32(buffer + offset + 8u);
    free(buffer);
    return true;
}

static bool mark_anode_reachable(struct checker *c, uint32_t number, bool *already)
{
    if (!set_contains(&c->allocated_anodes, number)) {
        errorf(c, "referenced anode %" PRIu32 " is not allocated", number);
        return false;
    }
    return set_add(c, &c->reachable_anodes, number, already);
}

static bool add_extent(struct checker *c, uint32_t start, uint32_t count,
                       uint32_t anode)
{
    uint64_t end = (uint64_t)start + count;
    uint32_t data_start = c->last_reserved + 1u;
    if (!count) return true;
    if (start < data_start || end > c->disksize_blocks || end <= start) {
        errorf(c, "anode %" PRIu32 " extent %" PRIu32 "+%" PRIu32
               " lies outside the data area", anode, start, count);
        return false;
    }
    if (c->extent_count == c->extent_capacity) {
        size_t capacity = c->extent_capacity ? c->extent_capacity * 2u : 256u;
        struct extent *next;
        if (capacity < c->extent_capacity || capacity > SIZE_MAX / sizeof(*next)) {
            errorf(c, "too many file extents");
            return false;
        }
        next = realloc(c->extents, capacity * sizeof(*next));
        if (!next) {
            errorf(c, "out of memory recording file extents");
            return false;
        }
        c->extents = next;
        c->extent_capacity = capacity;
    }
    c->extents[c->extent_count++] = (struct extent){start, count, anode};
    return true;
}

static bool scan_file_data(struct checker *c, uint32_t start, uint32_t count)
{
    uint8_t *buffer;
    uint32_t done = 0u;
    const uint32_t chunk_blocks = 2048u;
    if (c->metadata_only || !count) return true;
    buffer = malloc((size_t)chunk_blocks * c->fs_block_size);
    if (!buffer) {
        errorf(c, "out of memory scanning file data");
        return false;
    }
    while (done < count) {
        uint32_t take = count - done < chunk_blocks ? count - done : chunk_blocks;
        size_t bytes = (size_t)take * c->fs_block_size;
        if (!fs_read(c, start + done, take, buffer, bytes)) {
            free(buffer);
            return false;
        }
        c->data_bytes_read += bytes;
        done += take;
    }
    free(buffer);
    return true;
}

static bool check_file(struct checker *c, uint32_t head, uint64_t size,
                       const char *path, bool hard_link)
{
    struct u32set chain = {0};
    uint32_t current = head, steps = 0u;
    uint64_t total_blocks = 0u, needed;
    bool ok = true;
    if (!head) {
        errorf(c, "file '%s' has zero anode", path);
        return false;
    }
    while (current) {
        uint32_t clusters, block, next;
        bool chain_seen = false, globally_seen = false;
        if (++steps > MAX_CHAIN_STEPS ||
            !set_add(c, &chain, current, &chain_seen) || chain_seen) {
            if (chain_seen) errorf(c, "file '%s' has cyclic anode chain at %" PRIu32,
                                   path, current);
            ok = false;
            break;
        }
        if (!mark_anode_reachable(c, current, &globally_seen)) {
            ok = false;
            break;
        }
        if (globally_seen && !hard_link) {
            errorf(c, "file '%s' reuses anode %" PRIu32, path, current);
            ok = false;
            break;
        }
        if (!get_anode(c, current, &clusters, &block, &next)) {
            ok = false;
            break;
        }
        if ((!clusters && block != 0u && block != 0xffffffffu) ||
            (clusters && (!block || block == 0xffffffffu))) {
            errorf(c, "file '%s' has invalid anode geometry at %" PRIu32, path, current);
            ok = false;
            break;
        }
        if (UINT64_MAX - total_blocks < clusters) {
            errorf(c, "file '%s' allocation size overflows", path);
            ok = false;
            break;
        }
        total_blocks += clusters;
        if (!globally_seen || !hard_link) {
            if (!add_extent(c, block, clusters, current) ||
                !scan_file_data(c, block, clusters)) {
                ok = false;
                break;
            }
        }
        current = next;
    }
    needed = (size + c->fs_block_size - 1u) / c->fs_block_size;
    if (ok && (total_blocks < needed ||
               ((c->mode & MODE_LARGEFILE) && total_blocks != needed))) {
        errorf(c, "file '%s' needs %" PRIu64 " blocks but its chain has %" PRIu64,
               path, needed, total_blocks);
        ok = false;
    }
    set_destroy(&chain);
    return ok;
}

/* Reverse-packed extra fields. Bit 10 is the last known field, hence
 * the first stored word when present. Reject truncation, extra words
 * and unknown flags instead of interpreting them as a small file. */
static bool check_extra_words(const uint8_t *extra, size_t bytes, uint64_t *size)
{
    if (bytes < 2u || (bytes & 1u)) return false;
    uint16_t flags = be16(extra + bytes - 2u);
    if (flags & ~0x07ffu) return false;
    size_t words = 1u;
    for (unsigned bits = flags; bits; bits &= bits - 1u) ++words;
    if (words * 2u != bytes) return false;
    if (flags & 0x0400u) *size |= (uint64_t)be16(extra) << 32;
    return *size <= UINT64_C(0x7fffffffff);
}

static void names_destroy(struct name_list *list)
{
    size_t i;
    for (i = 0u; i < list->count; ++i) free(list->items[i]);
    free(list->items);
    memset(list, 0, sizeof(*list));
}

static uint32_t directory_upper_byte(uint8_t byte)
{
    if ((byte >= 0x61u && byte <= 0x7au) ||
        (byte >= 0xe0u && byte <= 0xf6u) ||
        (byte >= 0xf8u && byte <= 0xfeu)) return byte - 0x20u;
    return byte;
}

static bool same_directory_name(const char *a, const char *b)
{
    while (*a && *b && directory_upper_byte((uint8_t)*a) == directory_upper_byte((uint8_t)*b)) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static bool name_add(struct checker *c, struct name_list *list,
                     const char *name, const char *directory)
{
    size_t i;
    char *copy;
    for (i = 0u; i < list->count; ++i) {
        if (same_directory_name(list->items[i], name)) {
            errorf(c, "directory '%s' contains duplicate name '%s'", directory, name);
            return false;
        }
    }
    if (list->count == list->capacity) {
        size_t capacity = list->capacity ? list->capacity * 2u : 32u;
        char **next = realloc(list->items, capacity * sizeof(*next));
        if (!next) {
            errorf(c, "out of memory recording directory names");
            return false;
        }
        list->items = next;
        list->capacity = capacity;
    }
    copy = strdup(name);
    if (!copy) {
        errorf(c, "out of memory recording directory name");
        return false;
    }
    list->items[list->count++] = copy;
    return true;
}

static bool check_directory(struct checker *c, uint32_t head, uint32_t expected_parent,
                            const char *path, unsigned depth, bool hard_link);

static bool check_entry(struct checker *c, const uint8_t *record, size_t record_size,
                        const char *directory, uint32_t directory_anode,
                        unsigned depth, struct name_list *names)
{
    int8_t type;
    uint32_t anode;
    uint64_t size;
    size_t name_length, comment_offset, minimum;
    char name[MAX_NAME + 1u], path[1024];
    if (record_size < 20u) {
        errorf(c, "directory '%s' contains undersized record", directory);
        return false;
    }
    type = (int8_t)record[1u];
    anode = be32(record + 2u);
    size = be32(record + 6u);
    name_length = record[17u];
    if (!name_length || name_length > MAX_NAME || 18u + name_length > record_size) {
        errorf(c, "directory '%s' contains invalid filename length %zu",
               directory, name_length);
        return false;
    }
    memcpy(name, record + 18u, name_length);
    name[name_length] = '\0';
    if (memchr(name, '\0', name_length)) {
        errorf(c, "directory '%s' contains an embedded NUL in a filename", directory);
        return false;
    }
    comment_offset = 18u + name_length;
    if (comment_offset >= record_size ||
        (size_t)record[comment_offset] + comment_offset + 1u > record_size) {
        errorf(c, "entry '%s/%s' has an invalid comment field", directory, name);
        return false;
    }
    minimum = (20u + name_length + record[comment_offset]) & ~(size_t)1u;
    if (minimum > record_size) {
        errorf(c, "entry '%s/%s' base fields exceed its record", directory, name);
        return false;
    }
    if ((c->mode & MODE_LARGEFILE) &&
        !check_extra_words(record + minimum, record_size - minimum, &size)) {
        errorf(c, "invalid large-file extension or size in '%s/%s'", directory, name);
        return false;
    }
    if (!name_add(c, names, name, directory)) return false;
    if (snprintf(path, sizeof(path), !strcmp(directory, "/") ? "/%s" : "%s/%s",
                 directory, name) >= (int)sizeof(path)) {
        errorf(c, "path beneath '%s' exceeds checker limit", directory);
        return false;
    }
    c->entries++;
    if (type == 2 || type == 4) {
        c->directories++;
        if (type == 4) c->links++;
        return check_directory(c, anode, directory_anode, path, depth + 1u, type == 4);
    }
    if (type == -3 || type == -4 || type == -16) {
        c->files++;
        if (UINT64_MAX - c->file_bytes < size) {
            errorf(c, "total file sizes overflow at '%s'", path);
            return false;
        }
        c->file_bytes += size;
        if (type == -4) c->links++;
        return check_file(c, anode, size, path, type == -4);
    }
    if (type == 3) {
        c->links++;
        unsupportedf(c, "soft-link validation is not implemented (entry '%s')", path);
        return false;
    }
    if (type == -5) {
        return true;
    }
    errorf(c, "entry '%s' has unsupported object type %d", path, type);
    return false;
}

static uint32_t directory_name_hash(const uint8_t *record)
{
    uint32_t hash = 0u;
    for (size_t i = 0u; i < record[17u]; ++i)
        hash = hash * 33u + directory_upper_byte(record[18u + i]);
    return hash;
}

static bool index_node_layout(struct checker *c, const uint8_t *buffer,
                              uint32_t anode, const char *path)
{
    const uint8_t *items = buffer + DIR_HEADER_SIZE + INDEX_HEADER_SIZE;
    size_t count = be16(buffer + DIR_HEADER_SIZE + 2u);
    size_t max_count = (c->reserved_block_size - DIR_HEADER_SIZE - INDEX_HEADER_SIZE) /
                       INDEX_ITEM_SIZE;
    if (be16(buffer + DIR_HEADER_SIZE) || count > max_count ||
        (be16(buffer + 2u) == IXT_ROOT && !count)) {
        errorf(c, "directory '%s' has invalid index node layout at anode %" PRIu32,
               path, anode);
        return false;
    }
    for (size_t i = 0u; i < count; ++i) {
        const uint8_t *item = items + i * INDEX_ITEM_SIZE;
        uint32_t target = be32(item + 4u);
        /* The first item's stored key is not a search boundary. */
        if (!target || target == anode ||
            (i > 1u && be32(item) <= be32(item - INDEX_ITEM_SIZE))) {
            errorf(c, "directory '%s' has an invalid index item at anode %" PRIu32,
                   path, anode);
            return false;
        }
    }
    return true;
}

static bool record_directory_block(struct checker *c, struct directory_index *index,
                                   struct directory_block block)
{
    if (index->count == index->capacity) {
        size_t capacity = index->capacity ? index->capacity * 2u : 8u;
        struct directory_block *blocks = realloc(index->blocks, capacity * sizeof(*blocks));
        if (!blocks) {
            errorf(c, "out of memory recording directory index blocks");
            return false;
        }
        index->blocks = blocks;
        index->capacity = capacity;
    }
    index->blocks[index->count++] = block;
    return true;
}

static int compare_directory_anodes(const void *left, const void *right)
{
    const struct directory_block *a = left, *b = right;
    return (a->anode > b->anode) - (a->anode < b->anode);
}

static struct directory_block *directory_block_at(struct directory_index *index,
                                                   uint32_t anode)
{
    struct directory_block key = {.anode = anode};
    return bsearch(&key, index->blocks, index->count, sizeof(*index->blocks),
                   compare_directory_anodes);
}

static bool check_index_tree(struct checker *c, struct directory_index *index,
                             struct directory_block *node, uint16_t tag,
                             uint64_t lower, uint64_t upper, bool require_items,
                             const char *path)
{
    uint8_t buffer[4096];
    const uint8_t *items = buffer + DIR_HEADER_SIZE + INDEX_HEADER_SIZE;
    size_t count;
    if (!node || node->tag != tag || node->indexed ||
        (tag != IXT_LEAF && (node->has_entries || node->datestamp < c->index_epoch))) {
        errorf(c, "directory '%s' has an invalid or repeated index reference", path);
        return false;
    }
    node->indexed = true;
    if (tag == IXT_LEAF) {
        if (!node->hashes_ordered || (node->has_entries &&
            (node->first_hash < lower || node->last_hash >= upper))) {
            errorf(c, "directory '%s' has out-of-order or out-of-range leaf hashes at anode %"
                   PRIu32, path, node->anode);
            return false;
        }
        return true;
    }
    if (!reserved_read(c, node->block, buffer) ||
        !index_node_layout(c, buffer, node->anode, path)) return false;
    count = be16(buffer + DIR_HEADER_SIZE + 2u);
    if ((!count && require_items) || (count && be32(items) < lower)) {
        errorf(c, "directory '%s' has an empty or out-of-range child index at anode %"
               PRIu32, path, node->anode);
        return false;
    }
    for (size_t i = 0u; i < count; ++i) {
        const uint8_t *item = items + i * INDEX_ITEM_SIZE;
        uint64_t from = i ? be32(item) : lower;
        uint64_t to = i + 1u < count ? be32(item + INDEX_ITEM_SIZE) : upper;
        if (from >= to || from < lower || to > upper) {
            errorf(c, "directory '%s' has invalid index key ranges at anode %" PRIu32,
                   path, node->anode);
            return false;
        }
        if (!check_index_tree(c, index, directory_block_at(index, be32(item + 4u)),
                              tag == IXT_ROOT ? IXT_INDEX : IXT_LEAF,
                              from, to, tag == IXT_ROOT && count > 1u, path)) return false;
    }
    return true;
}

static void check_directory_index(struct checker *c, struct directory_index *index,
                                  uint32_t head, const char *path)
{
    struct directory_block *anchor = NULL;
    bool stale = false;
    if (!index->count) return;
    qsort(index->blocks, index->count, sizeof(*index->blocks), compare_directory_anodes);
    if (index->anchor) {
        anchor = directory_block_at(index, index->anchor);
        if (!anchor || anchor->tag < IXT_ROOT) {
            errorf(c, "directory '%s' has an invalid index anchor %" PRIu32,
                   path, index->anchor);
            return;
        }
        stale = anchor->datestamp < c->index_epoch;
    } else {
        /* The handler's unfinished reindex keeps its anchor in memory. */
        size_t roots = 0u, parts = 0u;
        struct directory_block *root = NULL, *part = NULL;
        for (size_t i = 0u; i < index->count; ++i) {
            struct directory_block *node = &index->blocks[i];
            if (node->datestamp < c->index_epoch) continue;
            if (node->tag == IXT_ROOT) {
                ++roots;
                root = node;
            }
            if (node->tag == IXT_INDEX) {
                ++parts;
                part = node;
            }
        }
        if (roots > 1u || (!roots && parts > 1u)) {
            errorf(c, "directory '%s' has no unique shadow index anchor", path);
            return;
        }
        anchor = roots ? root : part;
    }
    if (anchor && !stale &&
        !check_index_tree(c, index, anchor, anchor->tag, 0u, UINT64_C(0x100000000),
                          false, path)) return;
    for (size_t i = 0u; i < index->count; ++i) {
        const struct directory_block *node = &index->blocks[i];
        if (node->anode == head || node->indexed) continue;
        /* Deleting an entry can dirty a leaf whose old anchor remains stale. */
        if (stale && node->tag == IXT_LEAF) continue;
        if ((node->tag && node->datestamp >= c->index_epoch) ||
            (index->anchor && !stale && (node->tag || node->has_entries))) {
            errorf(c, "directory '%s' has an unreferenced index block or entry block at anode %"
                   PRIu32, path, node->anode);
        }
    }
}

static bool check_directory(struct checker *c, uint32_t head, uint32_t expected_parent,
                            const char *path, unsigned depth, bool hard_link)
{
    struct u32set chain = {0};
    struct name_list names = {0};
    struct directory_index index = {0};
    uint32_t current = head, steps = 0u;
    bool directory_seen, ok = true;
    if (!head || depth > MAX_DEPTH) {
        errorf(c, "directory '%s' has zero anode or exceeds %u levels", path, MAX_DEPTH);
        return false;
    }
    if (hard_link) {
        bool ignored;
        if (!set_add(c, &c->linked_directories, head, &ignored)) return false;
    }
    if (!set_add(c, &c->visited_directories, head, &directory_seen)) return false;
    if (directory_seen) {
        if (hard_link || set_contains(&c->linked_directories, head)) return true;
        errorf(c, "directory '%s' duplicates/cycles to anode %" PRIu32, path, head);
        return false;
    }
    while (current) {
        uint32_t clusters, block, next, offset;
        bool chain_seen = false, globally_seen = false;
        if (++steps > MAX_CHAIN_STEPS ||
            !set_add(c, &chain, current, &chain_seen) || chain_seen) {
            if (chain_seen) errorf(c, "directory '%s' has cyclic chain at anode %" PRIu32,
                                   path, current);
            ok = false;
            break;
        }
        if (!mark_anode_reachable(c, current, &globally_seen)) {
            ok = false;
            break;
        }
        if (globally_seen && !hard_link) {
            errorf(c, "directory '%s' reuses anode %" PRIu32, path, current);
            ok = false;
            break;
        }
        if (!get_anode(c, current, &clusters, &block, &next)) {
            ok = false;
            break;
        }
        if (!clusters || !block || block == UINT32_MAX ||
            ((c->mode & MODE_INDEXING) && clusters != 1u)) {
            errorf(c, "directory '%s' has invalid anode geometry at %" PRIu32,
                   path, current);
            ok = false;
            break;
        }
        for (offset = 0u; offset < clusters; ++offset) {
            uint32_t directory_block = block + offset;
            uint8_t *buffer;
            size_t position = DIR_HEADER_SIZE;
            struct directory_block node = {.anode = current, .block = directory_block,
                                           .hashes_ordered = true};
            if (!mark_reserved(c, directory_block, "directory", false)) {
                ok = false;
                break;
            }
            buffer = malloc(c->reserved_block_size);
            if (!buffer) {
                errorf(c, "out of memory reading directory '%s'", path);
                ok = false;
                break;
            }
            if (!reserved_read(c, directory_block, buffer)) {
                free(buffer);
                ok = false;
                break;
            }
            if (be16(buffer) != ID_DBLK) {
                errorf(c, "directory block %" PRIu32 " has ID 0x%04x instead of DB",
                       directory_block, be16(buffer));
                free(buffer);
                ok = false;
                break;
            }
            if (be32(buffer + 12u) != head)
                errorf(c, "directory block %" PRIu32 " records owner anode %" PRIu32
                       " instead of %" PRIu32, directory_block,
                       be32(buffer + 12u), head);
            if (!hard_link && be32(buffer + 16u) != expected_parent)
                errorf(c, "directory '%s' records parent %" PRIu32 " instead of %" PRIu32,
                       path, be32(buffer + 16u), expected_parent);
            if (c->mode & MODE_INDEXING) {
                node.tag = be16(buffer + 2u);
                node.datestamp = be32(buffer + 4u);
                if ((node.tag && node.tag < IXT_LEAF) || (current == head && node.tag) ||
                    (node.tag >= IXT_ROOT && node.datestamp > c->root_datestamp)) {
                    errorf(c, "directory '%s' has an invalid index tag or datestamp at anode %"
                           PRIu32, path, current);
                    free(buffer);
                    ok = false;
                    break;
                }
                if (current == head) index.anchor = be32(buffer + 8u);
                if (node.tag >= IXT_ROOT &&
                    (node.datestamp >= c->index_epoch || !buffer[position])) {
                    if (node.datestamp < c->index_epoch)
                        (void)index_node_layout(c, buffer, current, path);
                    if (!record_directory_block(c, &index, node)) ok = false;
                    free(buffer);
                    if (!ok) break;
                    continue;
                }
            }
            while (position < c->reserved_block_size && buffer[position]) {
                size_t record_size = buffer[position];
                if (record_size < 20u || record_size > c->reserved_block_size - position ||
                    ((c->mode & MODE_INDEXING) && ((record_size & 1u) ||
                     record_size == c->reserved_block_size - position))) {
                    errorf(c, "directory block %" PRIu32
                           " has invalid entry size %zu at offset %zu",
                           directory_block, record_size, position);
                    ok = false;
                    break;
                }
                if (!check_entry(c, buffer + position, record_size, path, head,
                                 depth, &names)) {
                    ok = false;
                    break;
                }
                if (node.tag == IXT_LEAF) {
                    uint32_t hash = directory_name_hash(buffer + position);
                    if (!node.has_entries) node.first_hash = hash;
                    else if (hash < node.last_hash) node.hashes_ordered = false;
                    node.last_hash = hash;
                }
                node.has_entries = true;
                position += record_size;
            }
            free(buffer);
            if (ok && (c->mode & MODE_INDEXING) &&
                !record_directory_block(c, &index, node)) ok = false;
            if (!ok) break;
        }
        if (!ok) break;
        current = next;
    }
    if (ok && (c->mode & MODE_INDEXING)) check_directory_index(c, &index, head, path);
    free(index.blocks);
    names_destroy(&names);
    set_destroy(&chain);
    return ok;
}

static int extent_compare(const void *left, const void *right)
{
    const struct extent *a = left, *b = right;
    if (a->start < b->start) return -1;
    if (a->start > b->start) return 1;
    if (a->count < b->count) return -1;
    if (a->count > b->count) return 1;
    return 0;
}

static bool prepare_extents(struct checker *c)
{
    size_t i;
    if (!c->extent_count) return true;
    qsort(c->extents, c->extent_count, sizeof(*c->extents), extent_compare);
    for (i = 1u; i < c->extent_count; ++i) {
        uint64_t previous_end = (uint64_t)c->extents[i - 1u].start +
                                c->extents[i - 1u].count;
        if (c->extents[i].start < previous_end) {
            errorf(c, "data extents overlap at block %" PRIu32
                   " (anodes %" PRIu32 " and %" PRIu32 ")",
                   c->extents[i].start, c->extents[i - 1u].anode,
                   c->extents[i].anode);
            return false;
        }
    }
    return true;
}

static bool extent_uses(const struct checker *c, size_t *cursor, uint32_t block)
{
    while (*cursor < c->extent_count &&
           (uint64_t)c->extents[*cursor].start + c->extents[*cursor].count <= block)
        (*cursor)++;
    return *cursor < c->extent_count && block >= c->extents[*cursor].start &&
           (uint64_t)block < (uint64_t)c->extents[*cursor].start +
                             c->extents[*cursor].count;
}

static bool scan_data_bitmap(struct checker *c)
{
    uint32_t longs_per = (c->reserved_block_size - 12u) / 4u;
    uint64_t bits_per = (uint64_t)longs_per * 32u;
    uint64_t bitmap_count = (c->data_blocks + bits_per - 1u) / bits_per;
    uint64_t sequence;
    uint64_t free_count = 0u;
    size_t extent_cursor = 0u;
    uint8_t *index = malloc(c->reserved_block_size);
    uint8_t *bitmap = malloc(c->reserved_block_size);
    uint32_t loaded_index_sequence = UINT32_MAX;
    if (!index || !bitmap) {
        free(index);
        free(bitmap);
        errorf(c, "out of memory scanning data bitmap");
        return false;
    }
    for (sequence = 0u; sequence < bitmap_count; ++sequence) {
        uint32_t index_sequence = (uint32_t)(sequence / c->indexes_per_block);
        uint32_t index_slot = (uint32_t)(sequence % c->indexes_per_block);
        size_t root_offset = 96u + (size_t)index_sequence * 4u;
        uint32_t index_block, bitmap_block;
        uint64_t first_bit = sequence * bits_per;
        uint64_t bit_limit = c->data_blocks - first_bit < bits_per
                           ? c->data_blocks - first_bit : bits_per;
        uint64_t local;
        /* Super-index volumes move anode indexes into EX/SB, freeing
         * all 104 slots in the root for bitmap indexes. */
        if (root_offset + 4u > ((c->mode & MODE_SUPERINDEX) ? 512u : 116u)) {
            errorf(c, "data bitmap needs more root index pointers than PFS3 provides");
            goto fail;
        }
        index_block = be32(c->root + root_offset);
        if (!index_block) {
            errorf(c, "data bitmap index sequence %" PRIu32 " is unallocated",
                   index_sequence);
            goto fail;
        }
        if (loaded_index_sequence != index_sequence) {
            if (!mark_reserved(c, index_block, "bitmap index", false) ||
                !reserved_read(c, index_block, index)) goto fail;
            if (be16(index) != ID_BMIBLK) {
                errorf(c, "block %" PRIu32 " has ID 0x%04x instead of MI",
                       index_block, be16(index));
                goto fail;
            }
            loaded_index_sequence = index_sequence;
        }
        bitmap_block = be32(index + 12u + (size_t)index_slot * 4u);
        if (!bitmap_block) {
            errorf(c, "missing data bitmap at sequence %" PRIu64, sequence);
            goto fail;
        }
        if (!mark_reserved(c, bitmap_block, "data bitmap", false) ||
            !reserved_read(c, bitmap_block, bitmap)) goto fail;
        if (be16(bitmap) != ID_BMBLK) {
            errorf(c, "block %" PRIu32 " has ID 0x%04x instead of BM",
                   bitmap_block, be16(bitmap));
            goto fail;
        }
        for (local = 0u; local < bit_limit; ++local) {
            uint64_t relative = first_bit + local;
            uint32_t data_block = c->last_reserved + 1u + (uint32_t)relative;
            uint32_t word = be32(bitmap + 12u + (size_t)(local / 32u) * 4u);
            bool free_bit = (word & (0x80000000u >> (local % 32u))) != 0u;
            bool used = extent_uses(c, &extent_cursor, data_block);
            if (free_bit) ++free_count;
            if (used && free_bit)
                errorf(c, "referenced data block %" PRIu32 " is marked free", data_block);
            else if (!used && !free_bit)
                errorf(c, "allocated data block %" PRIu32 " is unreachable", data_block);
        }
    }
    if (free_count != c->blocks_free)
        errorf(c, "root data-free count %" PRIu32 " differs from bitmap count %" PRIu64,
               c->blocks_free, free_count);
    free(index);
    free(bitmap);
    return true;
fail:
    free(index);
    free(bitmap);
    return false;
}

static const char *reserved_id_name(uint16_t id)
{
    switch (id) {
        case ID_DBLK: return "DB";
        case ID_ABLK: return "AB";
        case ID_IBLK: return "IB";
        case ID_SBLK: return "SB";
        case ID_EXT: return "EX";
        case ID_BMBLK: return "BM";
        case ID_BMIBLK: return "MI";
        default: return "unknown";
    }
}

static bool reserved_free_bit(struct checker *c, uint32_t index)
{
    size_t offset = 512u + 12u + (size_t)(index / 32u) * 4u;
    uint32_t word = be32(c->root + offset);
    return (word & (0x80000000u >> (index % 32u))) != 0u;
}

static bool check_reserved_bitmap(struct checker *c)
{
    uint8_t *buffer = malloc(c->reserved_block_size);
    uint32_t index, free_count = 0u;
    if (!buffer) {
        errorf(c, "out of memory checking reserved allocation bitmap");
        return false;
    }
    for (index = 0u; index < c->reserved_count; ++index) {
        bool free_bit = reserved_free_bit(c, index);
        uint32_t block = c->first_reserved + index * c->reserved_cluster;
        if (free_bit) ++free_count;
        if (c->reserved_reachable[index] && free_bit)
            errorf(c, "referenced reserved cluster %" PRIu32 " is marked free", block);
        else if (!c->reserved_reachable[index] && !free_bit) {
            if (reserved_read(c, block, buffer))
                errorf(c, "allocated reserved cluster %" PRIu32
                       " is unreachable (ID %s/0x%04x)", block,
                       reserved_id_name(be16(buffer)), be16(buffer));
        }
    }
    if (free_count != c->reserved_free)
        errorf(c, "root reserved-free count %" PRIu32
               " differs from bitmap count %" PRIu32, c->reserved_free, free_count);
    free(buffer);
    return true;
}

static void check_orphan_anodes(struct checker *c)
{
    size_t i;
    for (i = 0u; i < c->allocated_anodes.capacity; ++i) {
        uint32_t number;
        if (!c->allocated_anodes.used[i]) continue;
        number = c->allocated_anodes.keys[i];
        if (number <= ROOT_ANODE && number != ROOT_ANODE) continue;
        if (!set_contains(&c->reachable_anodes, number))
            errorf(c, "allocated anode %" PRIu32 " is unreachable", number);
    }
}

static void cleanup(struct checker *c)
{
    if (c->fp) fclose(c->fp);
    free(c->root);
    free(c->reserved_reachable);
    free(c->anode_maps);
    free(c->extents);
    set_destroy(&c->allocated_anodes);
    set_destroy(&c->reachable_anodes);
    set_destroy(&c->visited_directories);
    set_destroy(&c->linked_directories);
}

static void print_summary(const struct checker *c)
{
    char type[8];
    snprintf(type, sizeof(type), "PFS\\%u", (unsigned)(c->disk_type & 0xffu));
    printf("pfs3check %s\n", VERSION);
    printf("Volume:             %s\n", c->volume_name[0] ? c->volume_name : "(unnamed)");
    printf("On-disk type:       %s\n", type);
    printf("Partition:          %s%s\n", c->part.name,
           c->part.index ? " (RDB)" : " (raw)");
    printf("Filesystem blocks:  %" PRIu32 " bytes\n", c->fs_block_size);
    printf("Reserved blocks:    %" PRIu32 " bytes\n", c->reserved_block_size);
    printf("Entries:            %" PRIu64 "\n", c->entries);
    printf("Directories:        %" PRIu64 "\n", c->directories);
    printf("Files:              %" PRIu64 "\n", c->files);
    printf("Links:              %" PRIu64 "\n", c->links);
    printf("Recorded file data: %" PRIu64 " bytes\n", c->file_bytes);
    printf("File data read:     %" PRIu64 " bytes%s\n", c->data_bytes_read,
           c->metadata_only ? " (metadata-only requested)" : "");
    printf("Allocated anodes:   %zu\n", c->allocated_anodes.count);
    printf("Reachable anodes:   %zu\n", c->reachable_anodes.count);
    printf("Errors:             %u\n", c->errors);
    printf("Warnings:           %u\n", c->warnings);
    printf("Image access:       read-only\n");
    if (c->unsupported)
        printf("RESULT: UNSUPPORTED FEATURE; no clean verdict issued\n");
    else if (!c->errors && !c->warnings)
        printf("RESULT: CLEAN within the supported pfs3check %s profile\n", VERSION);
    else
        printf("RESULT: NOT CLEAN\n");
}

int main(int argc, char **argv)
{
    struct options options;
    struct checker checker;
    struct stat status;
    off_t image_size;
    int rc = parse_options(argc, argv, &options);
    if (rc) {
        usage(stderr);
        return rc;
    }
    memset(&checker, 0, sizeof(checker));
    checker.metadata_only = options.metadata_only;
    checker.verbose = options.verbose;
    if (lstat(options.image, &status) != 0) {
        fprintf(stderr, "cannot stat '%s': %s\n", options.image, strerror(errno));
        return 2;
    }
    if (!S_ISREG(status.st_mode)) {
        fprintf(stderr, "refusing non-regular image '%s'\n", options.image);
        return 2;
    }
    checker.fp = fopen(options.image, "rb");
    if (!checker.fp) {
        fprintf(stderr, "cannot open '%s': %s\n", options.image, strerror(errno));
        return 2;
    }
    if (fseeko(checker.fp, 0, SEEK_END) != 0 ||
        (image_size = ftello(checker.fp)) < 0) {
        fprintf(stderr, "cannot determine image size: %s\n", strerror(errno));
        cleanup(&checker);
        return 2;
    }
    checker.image_size = (uint64_t)image_size;
    if (!select_partition(&checker, &options) || !init_volume(&checker)) {
        print_summary(&checker);
        cleanup(&checker);
        return checker.unsupported ? 2 : 1;
    }
    if (checker.verbose) {
        fprintf(stderr, "checking metadata graph for volume '%s'...\n", checker.volume_name);
    }
    if (!scan_anode_metadata(&checker)) {
        print_summary(&checker);
        cleanup(&checker);
        return checker.unsupported ? 2 : 1;
    }
    checker.directories = 1u;
    if (!check_directory(&checker, ROOT_ANODE, 0u, "/", 0u, false)) {
        print_summary(&checker);
        cleanup(&checker);
        return checker.unsupported ? 2 : 1;
    }
    check_orphan_anodes(&checker);
    (void)prepare_extents(&checker);
    (void)scan_data_bitmap(&checker);
    (void)check_reserved_bitmap(&checker);
    print_summary(&checker);
    rc = checker.unsupported ? 2 : (checker.errors || checker.warnings ? 1 : 0);
    cleanup(&checker);
    return rc;
}
