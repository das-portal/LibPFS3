#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L

#include "pfs3_internal.h"

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>

#define ID_RDSK 0x5244534bu
#define ID_PART 0x50415254u
#define ID_DBLK 0x4442u
#define ID_ABLK 0x4142u
#define ID_IBLK 0x4942u
#define ID_SBLK 0x5342u
#define ID_EXT  0x4558u
#define ID_BMBLK 0x424du
#define ID_BMIBLK 0x4d49u
#define LAB_MARKER 0x4c414231u /* LAB1 */

#define ROOT_BLOCK_NUMBER 2u
#define MAX_SMALL_INDEX 98u
#define MAX_SUPER_INDEX 15u
#define MAX_CHAIN_STEPS 1000000u
#define MAX_DIRECTORY_BLOCKS 1000000u

struct pfs3_anode {
    uint32_t clustersize;
    uint32_t block_number;
    uint32_t next;
};

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 2, 3)))
#endif
static void set_error(struct pfs3_error *error, const char *fmt, ...)
{
    va_list ap;
    if (!error) {
        return;
    }
    va_start(ap, fmt);
    vsnprintf(error->message, sizeof(error->message), fmt, ap);
    va_end(ap);
}

static uint16_t be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) |
           (uint32_t)p[3];
}

static bool is_power_of_two_u32(uint32_t value)
{
    return value != 0 && (value & (value - 1u)) == 0;
}

static bool add_u64(uint64_t a, uint64_t b, uint64_t *out)
{
    if (UINT64_MAX - a < b) {
        return false;
    }
    *out = a + b;
    return true;
}

static bool mul_u64(uint64_t a, uint64_t b, uint64_t *out)
{
    if (a != 0 && b > UINT64_MAX / a) {
        return false;
    }
    *out = a * b;
    return true;
}

static bool read_exact_at(struct pfs3_image *image,
                          uint64_t offset,
                          void *buffer,
                          size_t length,
                          struct pfs3_error *error)
{
    return pfs3_storage_read(image, offset, buffer, length, error);
}

static bool checksum_valid(const uint8_t *block, size_t block_size)
{
    uint32_t summed_longs;
    uint32_t sum = 0;
    size_t i;

    if (block_size < 12) {
        return false;
    }
    summed_longs = be32(block + 4);
    if (summed_longs < 3 || (uint64_t)summed_longs * 4u > block_size) {
        return false;
    }
    for (i = 0; i < summed_longs; ++i) {
        sum += be32(block + i * 4u);
    }
    return sum == 0;
}

bool pfs3_image_open(struct pfs3_image *image, const char *path, struct pfs3_error *error)
{
    return pfs3_storage_open(image, path, false, error);
}

bool pfs3_image_open_rw(struct pfs3_image *image, const char *path, struct pfs3_error *error)
{
    return pfs3_storage_open(image, path, true, error);
}

void pfs3_image_close(struct pfs3_image *image)
{
    pfs3_storage_close(image);
}

static void read_bstr(const uint8_t *src, size_t src_size, char *dst, size_t dst_size)
{
    size_t length = src_size ? src[0] : 0;
    if (length > src_size - 1) {
        length = src_size - 1;
    }
    if (length >= dst_size) {
        length = dst_size - 1;
    }
    memcpy(dst, src + 1, length);
    dst[length] = '\0';
}

void pfs3_format_dostype(uint32_t dostype, char out[16])
{
    unsigned char a = (unsigned char)(dostype >> 24);
    unsigned char b = (unsigned char)(dostype >> 16);
    unsigned char c = (unsigned char)(dostype >> 8);
    unsigned char d = (unsigned char)dostype;

    if (isprint(a) && isprint(b) && isprint(c)) {
        if (isprint(d)) {
            snprintf(out, 16, "%c%c%c%c", a, b, c, d);
        } else {
            snprintf(out, 16, "%c%c%c\\%u", a, b, c, (unsigned)d);
        }
    } else {
        snprintf(out, 16, "0x%08" PRIx32, dostype);
    }
}

static bool is_pfs_dostype(uint32_t dostype)
{
    uint32_t prefix = dostype & 0xffffff00u;
    return prefix == 0x50465300u || prefix == 0x50445300u;
}

int pfs3_scan_partitions(struct pfs3_image *image,
                         struct pfs3_partition *partitions,
                         size_t capacity,
                         struct pfs3_error *error)
{
    uint8_t probe[512];
    uint8_t *rdb = NULL;
    uint8_t *part = NULL;
    uint32_t rdb_block_size = 0;
    uint32_t partition_block = 0;
    uint64_t rdb_offset = 0;
    unsigned scan_block;
    size_t count = 0;
    uint32_t seen[128];
    size_t seen_count = 0;

    for (scan_block = 0; scan_block < 16; ++scan_block) {
        uint64_t offset = (uint64_t)scan_block * 512u;
        if (offset + sizeof(probe) > image->size_bytes) {
            break;
        }
        if (!read_exact_at(image, offset, probe, sizeof(probe), error)) {
            return -1;
        }
        if (be32(probe) == ID_RDSK) {
            rdb_block_size = be32(probe + 16);
            rdb_offset = offset;
            break;
        }
    }

    if (!rdb_block_size) {
        return 0;
    }
    if (!is_power_of_two_u32(rdb_block_size) || rdb_block_size < 512 || rdb_block_size > 65536) {
        set_error(error, "RDB reports unsupported block size %" PRIu32, rdb_block_size);
        return -1;
    }

    rdb = malloc(rdb_block_size);
    part = malloc(rdb_block_size);
    if (!rdb || !part) {
        set_error(error, "out of memory while reading RDB");
        free(rdb);
        free(part);
        return -1;
    }
    if (!read_exact_at(image, rdb_offset, rdb, rdb_block_size, error)) {
        free(rdb);
        free(part);
        return -1;
    }
    if (!checksum_valid(rdb, rdb_block_size)) {
        set_error(error, "RDB checksum is invalid");
        free(rdb);
        free(part);
        return -1;
    }
    partition_block = be32(rdb + 28);

    while (partition_block != 0xffffffffu && partition_block != 0u) {
        uint64_t part_offset;
        uint32_t next;
        uint32_t env[17];
        uint32_t surfaces, blocks_per_track, low_cyl, high_cyl;
        uint64_t cylinder_blocks, start_blocks, block_count;
        uint64_t start_bytes, size_bytes;
        size_t i;
        bool duplicate = false;

        if (seen_count >= sizeof(seen) / sizeof(seen[0])) {
            set_error(error, "RDB partition chain is too long");
            free(rdb);
            free(part);
            return -1;
        }
        for (i = 0; i < seen_count; ++i) {
            if (seen[i] == partition_block) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) {
            set_error(error, "loop detected in RDB partition chain at block %" PRIu32,
                      partition_block);
            free(rdb);
            free(part);
            return -1;
        }
        seen[seen_count++] = partition_block;

        if (!mul_u64(partition_block, rdb_block_size, &part_offset) ||
            part_offset + rdb_block_size > image->size_bytes) {
            set_error(error, "RDB partition block %" PRIu32 " lies outside image",
                      partition_block);
            free(rdb);
            free(part);
            return -1;
        }
        if (!read_exact_at(image, part_offset, part, rdb_block_size, error)) {
            free(rdb);
            free(part);
            return -1;
        }
        if (be32(part) != ID_PART) {
            set_error(error, "RDB partition chain points to non-PART block %" PRIu32,
                      partition_block);
            free(rdb);
            free(part);
            return -1;
        }
        if (!checksum_valid(part, rdb_block_size)) {
            set_error(error, "partition block %" PRIu32 " checksum is invalid",
                      partition_block);
            free(rdb);
            free(part);
            return -1;
        }
        next = be32(part + 16);
        for (i = 0; i < 17; ++i) {
            env[i] = be32(part + 128 + i * 4u);
        }
        surfaces = env[3];
        blocks_per_track = env[5];
        low_cyl = env[9];
        high_cyl = env[10];

        if (!surfaces || !blocks_per_track || high_cyl < low_cyl ||
            !mul_u64(surfaces, blocks_per_track, &cylinder_blocks) ||
            !mul_u64(low_cyl, cylinder_blocks, &start_blocks) ||
            !mul_u64((uint64_t)high_cyl - low_cyl + 1u, cylinder_blocks, &block_count) ||
            !mul_u64(start_blocks, rdb_block_size, &start_bytes) ||
            !mul_u64(block_count, rdb_block_size, &size_bytes)) {
            set_error(error, "partition %zu has invalid or overflowing geometry", count + 1);
            free(rdb);
            free(part);
            return -1;
        }

        if (count < capacity) {
            struct pfs3_partition *out = &partitions[count];
            memset(out, 0, sizeof(*out));
            out->index = (unsigned)count + 1u;
            read_bstr(part + 36, 32, out->name, sizeof(out->name));
            out->flags = be32(part + 20);
            out->dostype = env[16];
            out->rdb_block_size = rdb_block_size;
            out->fs_block_size = env[1] >= 128 && env[1] <= 16384 ? env[1] * 4u : rdb_block_size;
            if (env[4] > 1u && out->fs_block_size < 4096u) {
                uint64_t logical = (uint64_t)out->fs_block_size * env[4];
                /* PFS3aio rounds the sectors-per-block geometry down to a power of two. */
                out->fs_block_size = logical >= 4096u ? 4096u :
                                     logical >= 2048u ? 2048u :
                                     logical >= 1024u ? 1024u : 512u;
            }
            out->offset_bytes = start_bytes;
            out->size_bytes = size_bytes;
        }
        ++count;
        partition_block = next;
    }

    free(rdb);
    free(part);
    if (count > capacity) {
        set_error(error, "image has %zu partitions but caller supplied space for %zu", count,
                  capacity);
        return -1;
    }
    return (int)count;
}

static bool volume_read_bytes(struct pfs3_volume *volume,
                              uint64_t relative_offset,
                              void *buffer,
                              size_t length,
                              struct pfs3_error *error)
{
    uint64_t absolute;
    uint64_t end;
    if (!add_u64(relative_offset, (uint64_t)length, &end) ||
        end > volume->partition.size_bytes) {
        set_error(error,
                  "PFS3 read outside partition: offset=%" PRIu64 ", length=%zu, partition=%" PRIu64,
                  relative_offset, length, volume->partition.size_bytes);
        return false;
    }
    if (!add_u64(volume->partition.offset_bytes, relative_offset, &absolute)) {
        set_error(error, "partition offset overflow");
        return false;
    }
    return read_exact_at(volume->image, absolute, buffer, length, error);
}

static bool volume_read_blocks(struct pfs3_volume *volume,
                               uint32_t block_number,
                               uint32_t block_count,
                               void *buffer,
                               struct pfs3_error *error)
{
    uint64_t offset;
    uint64_t bytes;
    if (!mul_u64(block_number, volume->fs_block_size, &offset) ||
        !mul_u64(block_count, volume->fs_block_size, &bytes) ||
        bytes > SIZE_MAX) {
        set_error(error, "block read size overflow");
        return false;
    }
    return volume_read_bytes(volume, offset, buffer, (size_t)bytes, error);
}

static bool root_candidate(struct pfs3_image *image,
                           uint64_t partition_offset,
                           uint64_t partition_size,
                           uint32_t block_size,
                           uint8_t root[512])
{
    uint8_t boot[4];
    uint64_t root_offset;
    struct pfs3_error ignored;
    uint32_t boot_id, root_id;
    uint16_t reserved_size, root_cluster;

    memset(&ignored, 0, sizeof(ignored));
    if (!is_power_of_two_u32(block_size) || block_size < 512 || block_size > 65536) {
        return false;
    }
    if (partition_size < (uint64_t)block_size * 3u ||
        partition_offset > image->size_bytes ||
        partition_size > image->size_bytes - partition_offset) {
        return false;
    }
    if (!read_exact_at(image, partition_offset, boot, sizeof(boot), &ignored)) {
        return false;
    }
    boot_id = be32(boot);
    if (boot_id != PFS3_ID_PFS1 && boot_id != PFS3_ID_PFS2 &&
        boot_id != PFS3_ID_PFS3) {
        return false;
    }
    root_offset = partition_offset + (uint64_t)ROOT_BLOCK_NUMBER * block_size;
    if (!read_exact_at(image, root_offset, root, 512, &ignored)) {
        return false;
    }
    root_id = be32(root);
    reserved_size = be16(root + 64);
    root_cluster = be16(root + 66);
    if (root_id != PFS3_ID_PFS1 && root_id != PFS3_ID_PFS2 &&
        root_id != PFS3_ID_PFS3) {
        return false;
    }
    if (!is_power_of_two_u32(reserved_size) || reserved_size < 512 ||
        reserved_size % block_size != 0 || root_cluster < 1 || root_cluster > 521) {
        return false;
    }
    return true;
}

static bool choose_partition(struct pfs3_volume *volume,
                             struct pfs3_image *image,
                             const struct pfs3_open_options *options,
                             struct pfs3_error *error)
{
    struct pfs3_partition parts[PFS3_MAX_PARTITIONS];
    int count;
    int selected = -1;
    int pfs_count = 0;
    int sole_pfs = -1;
    uint8_t candidate[512];
    static const uint32_t guesses[] = {512, 1024, 2048, 4096};
    size_t i;

    memset(&volume->partition, 0, sizeof(volume->partition));

    if (options->raw || options->offset_set) {
        volume->partition.index = 0;
        snprintf(volume->partition.name, sizeof(volume->partition.name), "raw");
        volume->partition.offset_bytes = options->offset_set ? options->offset_bytes : 0;
        if (volume->partition.offset_bytes >= image->size_bytes) {
            set_error(error, "raw partition offset lies outside image");
            return false;
        }
        volume->partition.size_bytes = image->size_bytes - volume->partition.offset_bytes;
        if (options->block_size_set) {
            volume->partition.fs_block_size = options->block_size;
            if (!root_candidate(image, volume->partition.offset_bytes,
                                volume->partition.size_bytes,
                                volume->partition.fs_block_size, candidate)) {
                set_error(error, "no valid PFS3 volume found at raw offset with block size %" PRIu32,
                          volume->partition.fs_block_size);
                return false;
            }
        } else {
            for (i = 0; i < sizeof(guesses) / sizeof(guesses[0]); ++i) {
                if (root_candidate(image, volume->partition.offset_bytes,
                                   volume->partition.size_bytes, guesses[i], candidate)) {
                    volume->partition.fs_block_size = guesses[i];
                    break;
                }
            }
            if (!volume->partition.fs_block_size) {
                set_error(error,
                          "no raw PFS3 volume detected; specify --offset and --block-size if needed");
                return false;
            }
        }
        return true;
    }

    count = pfs3_scan_partitions(image, parts, PFS3_MAX_PARTITIONS, error);
    if (count < 0) {
        return false;
    }
    if (count == 0) {
        struct pfs3_open_options raw_options = *options;
        raw_options.raw = true;
        return choose_partition(volume, image, &raw_options, error);
    }

    if (options->partition_set) {
        if (options->partition_index < 1 || options->partition_index > (unsigned)count) {
            set_error(error, "partition %u does not exist; image has %d partitions",
                      options->partition_index, count);
            return false;
        }
        selected = (int)options->partition_index - 1;
    } else if (options->partition_name_set) {
        int n;
        for (n = 0; n < count; ++n) {
            if (strcasecmp(parts[n].name, options->partition_name) == 0) {
                selected = n;
                break;
            }
        }
        if (selected < 0) {
            set_error(error, "no RDB partition named '%s'", options->partition_name);
            return false;
        }
    } else {
        int n;
        for (n = 0; n < count; ++n) {
            if (is_pfs_dostype(parts[n].dostype)) {
                ++pfs_count;
                sole_pfs = n;
            }
        }
        if (pfs_count == 1) {
            selected = sole_pfs;
        } else if (pfs_count == 0 && count == 1) {
            selected = 0;
        } else {
            set_error(error,
                      "image contains %d partitions (%d PFS-labelled); select one with --partition N or --partition-name NAME",
                      count, pfs_count);
            return false;
        }
    }

    volume->partition = parts[selected];
    if (options->block_size_set) {
        volume->partition.fs_block_size = options->block_size;
    }
    if (!root_candidate(image, volume->partition.offset_bytes,
                        volume->partition.size_bytes,
                        volume->partition.fs_block_size, candidate)) {
        /* Older PFS handlers ignored SectorsPerBlock. Use the physical geometry
         * only when a root at that geometry is actually present. */
        if (!options->block_size_set &&
            volume->partition.rdb_block_size < volume->partition.fs_block_size &&
            root_candidate(image, volume->partition.offset_bytes,
                           volume->partition.size_bytes,
                           volume->partition.rdb_block_size, candidate)) {
            volume->partition.fs_block_size = volume->partition.rdb_block_size;
            return true;
        }
        set_error(error,
                  "partition %u (%s) does not contain a recognised PFS3 volume using block size %" PRIu32,
                  volume->partition.index, volume->partition.name,
                  volume->partition.fs_block_size);
        return false;
    }
    return true;
}

uint64_t pfs3_file_size_limit(const struct pfs3_volume *volume)
{
    bool pfs3_root;
    if (!volume || !volume->image) return 0;
    pfs3_root = volume->root.disk_type == PFS3_ID_PFS3;
    if (pfs3_root != pfs3_directory_indexing(volume)) return 0;
    if (volume->large_file) {
        return (volume->root.disk_type == PFS3_ID_PFS2 || pfs3_root) && volume->dir_extension
             ? PFS3_MAX_LARGE_FILE_SIZE : 0;
    }
    return volume->root.disk_type == PFS3_ID_PFS1 || volume->root.disk_type == PFS3_ID_PFS2 || pfs3_root
         ? PFS3_MAX_STANDARD_FILE_SIZE : 0;
}

bool pfs3_volume_open(struct pfs3_volume *volume,
                      struct pfs3_image *image,
                      const struct pfs3_open_options *options,
                      struct pfs3_error *error)
{
    uint8_t root[512];
    uint8_t *extension = NULL;
    uint32_t i;

    memset(volume, 0, sizeof(*volume));
    volume->image = image;
    if (!choose_partition(volume, image, options, error)) {
        return false;
    }
    volume->fs_block_size = volume->partition.fs_block_size;
    if (!volume_read_bytes(volume, (uint64_t)ROOT_BLOCK_NUMBER * volume->fs_block_size,
                           root, sizeof(root), error)) {
        return false;
    }

    volume->root.disk_type = be32(root + 0);
    volume->root.options = be32(root + 4);
    if ((volume->root.disk_type == PFS3_ID_PFS3) != pfs3_directory_indexing(volume)) {
        set_error(error, "PFS\\3 root type and MODE_INDEXING must agree");
        return false;
    }
    volume->root.datestamp = be32(root + 8);
    volume->root.creation_day = be16(root + 12);
    volume->root.creation_minute = be16(root + 14);
    volume->root.creation_tick = be16(root + 16);
    volume->root.protection = be16(root + 18);
    read_bstr(root + 20, 32, volume->root.volume_name, sizeof(volume->root.volume_name));
    volume->root.last_reserved = be32(root + 52);
    volume->root.first_reserved = be32(root + 56);
    volume->root.reserved_free = be32(root + 60);
    volume->root.reserved_block_size = be16(root + 64);
    volume->root.root_cluster_blocks = be16(root + 66);
    volume->root.blocks_free = be32(root + 68);
    volume->root.always_free = be32(root + 72);
    volume->root.roving = be32(root + 76) * 32u;
    volume->root.disksize_blocks = be32(root + 84);
    volume->root.extension_block = be32(root + 88);
    volume->lab_write_profile = (be32(root + 92) == LAB_MARKER);

    volume->reserved_block_size = volume->root.reserved_block_size;
    if (!volume->reserved_block_size || volume->reserved_block_size % volume->fs_block_size != 0) {
        set_error(error, "reserved block size %" PRIu32 " is incompatible with filesystem block size %" PRIu32,
                  volume->reserved_block_size, volume->fs_block_size);
        return false;
    }
    volume->reserved_cluster = volume->reserved_block_size / volume->fs_block_size;
    if (volume->reserved_block_size < 16) {
        set_error(error, "reserved block size is too small");
        return false;
    }
    volume->anodes_per_block = (volume->reserved_block_size - 16u) / 12u;
    volume->indexes_per_block = (volume->reserved_block_size - 12u) / 4u;
    if (!volume->anodes_per_block || !volume->indexes_per_block) {
        set_error(error, "invalid PFS3 anode/index geometry");
        return false;
    }

    volume->split_anodes = (volume->root.options & PFS3_MODE_SPLITTED_ANODES) != 0;
    volume->super_index = (volume->root.options & PFS3_MODE_SUPERINDEX) != 0;
    volume->dir_extension = (volume->root.options & PFS3_MODE_DIR_EXTENSION) != 0;
    volume->large_file = (volume->root.options & PFS3_MODE_LARGEFILE) != 0;

    /* Native larger logical blocks use a physical-sector count in the root.
     * A raw image can also carry an older formatter's logical count. */
    if (volume->fs_block_size > 512u) {
        uint64_t partition_blocks = volume->partition.size_bytes / volume->fs_block_size;
        uint64_t root_blocks = volume->root.disksize_blocks;
        uint32_t sector = volume->partition.rdb_block_size;
        if (volume->partition.index && (volume->root.options & PFS3_MODE_SIZEFIELD)) {
            if (partition_blocks > UINT32_MAX ||
                volume->partition.offset_bytes % volume->fs_block_size ||
                volume->partition.size_bytes % volume->fs_block_size ||
                root_blocks * sector != volume->partition.size_bytes) {
                set_error(error, "PFS3 root size or logical block alignment does not match the RDB partition");
                return false;
            }
            volume->root.disksize_blocks = (uint32_t)partition_blocks;
        } else if (root_blocks > partition_blocks && root_blocks % partition_blocks == 0u &&
            is_power_of_two_u32((uint32_t)(root_blocks / partition_blocks)) &&
            root_blocks / partition_blocks <= volume->fs_block_size / 512u) {
            volume->root.disksize_blocks = (uint32_t)partition_blocks;
        }
    }

    for (i = 0; i < 99; ++i) {
        volume->small_index_blocks[i] = be32(root + 116 + i * 4u);
    }

    if (pfs3_directory_indexing(volume) &&
        (!pfs3_file_size_limit(volume) ||
         !(volume->root.options & PFS3_MODE_HARDDISK) ||
         volume->reserved_block_size > 4096u ||
         !volume->root.disksize_blocks ||
         volume->root.disksize_blocks > volume->partition.size_bytes / volume->fs_block_size ||
         volume->root.first_reserved > volume->root.last_reserved ||
         volume->root.last_reserved >= volume->root.disksize_blocks ||
         volume->root.extension_block < volume->root.first_reserved ||
         (uint64_t)volume->root.extension_block + volume->reserved_cluster >
          (uint64_t)volume->root.last_reserved + 1u ||
         (volume->root.extension_block - volume->root.first_reserved) % volume->reserved_cluster)) {
        set_error(error, "invalid indexed PFS3 volume geometry or file-size format");
        return false;
    }

    if (volume->super_index || pfs3_directory_indexing(volume)) {
        if (!(volume->root.options & PFS3_MODE_EXTENSION) || !volume->root.extension_block) {
            set_error(error, "PFS3 options require a root extension");
            return false;
        }
        extension = malloc(volume->reserved_block_size);
        if (!extension) {
            set_error(error, "out of memory reading root extension");
            return false;
        }
        if (!volume_read_blocks(volume, volume->root.extension_block,
                                volume->reserved_cluster, extension, error)) {
            free(extension);
            return false;
        }
        if (be16(extension) != ID_EXT) {
            set_error(error, "root extension block has ID 0x%04x instead of EX", be16(extension));
            free(extension);
            return false;
        }
        if (volume->super_index) {
            volume->anode_roving_sequence = be16(extension + 50);
            volume->anode_roving_valid = true;
            for (i = 0; i < 16; ++i) {
                volume->super_index_blocks[i] = be32(extension + 64 + i * 4u);
            }
        }
        free(extension);
    }

    return true;
}

static bool read_reserved_block(struct pfs3_volume *volume,
                                uint32_t block_number,
                                uint8_t *buffer,
                                struct pfs3_error *error)
{
    return volume_read_blocks(volume, block_number, volume->reserved_cluster, buffer, error);
}

static bool get_index_block_number(struct pfs3_volume *volume,
                                   uint32_t index_sequence,
                                   uint32_t *block_number,
                                   struct pfs3_error *error)
{
    uint8_t *super_block;
    uint32_t super_sequence, super_offset, super_block_number;

    if (!volume->super_index) {
        if (index_sequence > MAX_SMALL_INDEX) {
            set_error(error, "index sequence %" PRIu32 " exceeds small-index limit", index_sequence);
            return false;
        }
        *block_number = volume->small_index_blocks[index_sequence];
        if (!*block_number) {
            set_error(error, "index sequence %" PRIu32 " is unallocated", index_sequence);
            return false;
        }
        return true;
    }

    super_sequence = index_sequence / volume->indexes_per_block;
    super_offset = index_sequence % volume->indexes_per_block;
    if (super_sequence > MAX_SUPER_INDEX) {
        set_error(error, "super-index sequence %" PRIu32 " exceeds PFS3 limit", super_sequence);
        return false;
    }
    super_block_number = volume->super_index_blocks[super_sequence];
    if (!super_block_number) {
        set_error(error, "super-index block %" PRIu32 " is unallocated", super_sequence);
        return false;
    }

    super_block = malloc(volume->reserved_block_size);
    if (!super_block) {
        set_error(error, "out of memory reading super-index block");
        return false;
    }
    if (!read_reserved_block(volume, super_block_number, super_block, error)) {
        free(super_block);
        return false;
    }
    if (be16(super_block) != ID_SBLK) {
        set_error(error, "block %" PRIu32 " has ID 0x%04x instead of SB",
                  super_block_number, be16(super_block));
        free(super_block);
        return false;
    }
    if (12u + (uint64_t)super_offset * 4u + 4u > volume->reserved_block_size) {
        set_error(error, "super-index offset lies outside block");
        free(super_block);
        return false;
    }
    *block_number = be32(super_block + 12 + super_offset * 4u);
    free(super_block);
    if (!*block_number) {
        set_error(error, "index block reference is zero");
        return false;
    }
    return true;
}

static bool get_anode(struct pfs3_volume *volume,
                      uint32_t anode_number,
                      struct pfs3_anode *anode,
                      struct pfs3_error *error)
{
    uint32_t anode_sequence, anode_offset;
    uint32_t index_sequence, index_offset;
    uint32_t index_block_number, anode_block_number;
    uint8_t *index_block = NULL;
    uint8_t *anode_block = NULL;
    uint64_t node_offset;
    bool ok = false;

    if (volume->split_anodes) {
        anode_sequence = anode_number >> 16;
        anode_offset = anode_number & 0xffffu;
    } else {
        anode_sequence = anode_number / volume->anodes_per_block;
        anode_offset = anode_number % volume->anodes_per_block;
    }
    if (anode_offset >= volume->anodes_per_block) {
        set_error(error, "anode offset %" PRIu32 " exceeds block capacity", anode_offset);
        return false;
    }

    index_sequence = anode_sequence / volume->indexes_per_block;
    index_offset = anode_sequence % volume->indexes_per_block;
    if (!get_index_block_number(volume, index_sequence, &index_block_number, error)) {
        return false;
    }

    index_block = malloc(volume->reserved_block_size);
    anode_block = malloc(volume->reserved_block_size);
    if (!index_block || !anode_block) {
        set_error(error, "out of memory resolving anode");
        goto out;
    }
    if (!read_reserved_block(volume, index_block_number, index_block, error)) {
        goto out;
    }
    if (be16(index_block) != ID_IBLK) {
        set_error(error, "block %" PRIu32 " has ID 0x%04x instead of IB",
                  index_block_number, be16(index_block));
        goto out;
    }
    if (12u + (uint64_t)index_offset * 4u + 4u > volume->reserved_block_size) {
        set_error(error, "index offset lies outside block");
        goto out;
    }
    anode_block_number = be32(index_block + 12 + index_offset * 4u);
    if (!anode_block_number) {
        set_error(error, "anode block reference for anode %" PRIu32 " is zero", anode_number);
        goto out;
    }
    if (!read_reserved_block(volume, anode_block_number, anode_block, error)) {
        goto out;
    }
    if (be16(anode_block) != ID_ABLK) {
        set_error(error, "block %" PRIu32 " has ID 0x%04x instead of AB",
                  anode_block_number, be16(anode_block));
        goto out;
    }
    node_offset = 16u + (uint64_t)anode_offset * 12u;
    if (node_offset + 12u > volume->reserved_block_size) {
        set_error(error, "anode %" PRIu32 " lies outside its anode block", anode_number);
        goto out;
    }
    anode->clustersize = be32(anode_block + node_offset);
    anode->block_number = be32(anode_block + node_offset + 4);
    anode->next = be32(anode_block + node_offset + 8);
    ok = true;

out:
    free(index_block);
    free(anode_block);
    return ok;
}

bool pfs3_dir_size_high(const uint8_t *extra, size_t length,
                       size_t *offset, uint16_t *high)
{
    uint16_t flags;
    size_t cursor;

    *offset = 0;
    *high = 0;
    if (!length) return true;
    if (length < 2u || (length & 1u)) return false;

    /* The flags are last. Present fields are packed in descending bit order. */
    flags = be16(extra + length - 2u);
    cursor = length - 2u;
    for (unsigned bit = 1u; bit <= UINT16_MAX; bit <<= 1) {
        if (!(flags & bit) && bit != PFS3_DIR_SIZE_HIGH_FLAG) continue;
        if (flags & bit) {
            if (cursor < 2u) return false;
            cursor -= 2u;
        }
        if (bit == PFS3_DIR_SIZE_HIGH_FLAG) {
            *offset = cursor;
            if (flags & bit) *high = be16(extra + cursor);
        }
    }
    return cursor == 0u;
}

bool pfs3_indexed_dir_block(const struct pfs3_volume *volume, uint32_t directory,
                            uint32_t block_number, bool head, const uint8_t *block,
                            uint16_t *tag, struct pfs3_error *error)
{
    *tag = be16(block + 2u);
    if (block_number < volume->root.first_reserved ||
        (uint64_t)block_number + volume->reserved_cluster > (uint64_t)volume->root.last_reserved + 1u ||
        (block_number - volume->root.first_reserved) % volume->reserved_cluster ||
        be32(block + 12u) != directory ||
        (*tag && (head || *tag < PFS3_IX_TAG_LEAF))) {
        set_error(error, "invalid indexed directory block %" PRIu32 " (owner or tag)", block_number);
        return false;
    }
    if (*tag >= PFS3_IX_TAG_ROOT &&
        (be16(block + PFS3_DIR_HEADER_SIZE) != 0u ||
         be16(block + PFS3_DIR_HEADER_SIZE + 2u) >
         (volume->reserved_block_size - PFS3_DIR_HEADER_SIZE - PFS3_IX_NODE_HEADER_SIZE) /
          PFS3_IX_ITEM_SIZE)) {
        set_error(error, "invalid index metadata in directory block %" PRIu32, block_number);
        return false;
    }
    return true;
}

/* The native anode walk sees all real entries even when the head has no
 * anchor during a shadow rebuild, or the anchored index predates the epoch. */
bool pfs3_list_directory(struct pfs3_volume *volume,
                         uint32_t directory_anode,
                         pfs3_list_callback callback,
                         void *userdata,
                         struct pfs3_error *error)
{
    uint32_t current = directory_anode;
    uint32_t chain_steps = 0;
    uint32_t cycle_mark = directory_anode, cycle_span = 1u, cycle_steps = 0u;
    uint64_t directory_blocks = 0;
    bool indexed = pfs3_directory_indexing(volume);
    uint8_t *block = malloc(volume->reserved_block_size);

    if (!block) {
        set_error(error, "out of memory listing directory");
        return false;
    }

    while (current) {
        struct pfs3_anode anode;
        uint32_t block_offset;
        if (++chain_steps > MAX_CHAIN_STEPS) {
            set_error(error, "anode chain is unreasonably long or cyclic");
            free(block);
            return false;
        }
        if (!get_anode(volume, current, &anode, error)) {
            free(block);
            return false;
        }
        if (!anode.clustersize || anode.block_number == 0xffffffffu) {
            set_error(error, "directory anode %" PRIu32 " is uninitialised", current);
            free(block);
            return false;
        }
        if (indexed && anode.clustersize != 1u) {
            set_error(error, "unsupported multi-block indexed directory anode %" PRIu32, current);
            free(block);
            return false;
        }
        if (anode.next == current || (indexed && anode.next && anode.next == cycle_mark)) {
            set_error(error, "cyclic directory anode chain at %" PRIu32, current);
            free(block);
            return false;
        }

        for (block_offset = 0; block_offset < anode.clustersize; ++block_offset) {
            size_t position = PFS3_DIR_HEADER_SIZE;
            if (++directory_blocks > MAX_DIRECTORY_BLOCKS) {
                set_error(error, "directory contains too many blocks");
                free(block);
                return false;
            }
            if (!read_reserved_block(volume, anode.block_number + block_offset, block, error)) {
                free(block);
                return false;
            }
            if (be16(block) != ID_DBLK) {
                set_error(error, "directory block %" PRIu32 " has ID 0x%04x instead of DB",
                          anode.block_number + block_offset, be16(block));
                free(block);
                return false;
            }
            if (indexed) {
                uint16_t tag;
                if (!pfs3_indexed_dir_block(volume, directory_anode, anode.block_number,
                                            directory_blocks == 1u, block, &tag, error)) {
                    free(block);
                    return false;
                }
                if (tag >= PFS3_IX_TAG_ROOT) continue;
            }

            while (position < volume->reserved_block_size) {
                uint8_t next = block[position];
                struct pfs3_dir_entry entry;
                size_t name_length;
                size_t comment_offset;
                size_t comment_length = 0;
                int rc;

                if (next == 0) {
                    break;
                }
                if (next < 20 || position + next > volume->reserved_block_size ||
                    (indexed && ((next & 1u) || position + next == volume->reserved_block_size))) {
                    set_error(error, "invalid directory entry size %u at block offset %zu",
                              (unsigned)next, position);
                    free(block);
                    return false;
                }
                name_length = block[position + 17];
                if (name_length > PFS3_MAX_NAME || 18u + name_length > next ||
                    (indexed && (!name_length || 18u + name_length == next ||
                                 memchr(block + position + 18u, 0, name_length)))) {
                    set_error(error, "invalid filename length %zu in directory entry", name_length);
                    free(block);
                    return false;
                }

                memset(&entry, 0, sizeof(entry));
                entry.type = (int8_t)block[position + 1];
                entry.anode = be32(block + position + 2);
                entry.size = be32(block + position + 6);
                entry.creation_day = be16(block + position + 10);
                entry.creation_minute = be16(block + position + 12);
                entry.creation_tick = be16(block + position + 14);
                entry.protection = block[position + 16];
                memcpy(entry.name, block + position + 18, name_length);
                entry.name[name_length] = '\0';

                comment_offset = position + 18u + name_length;
                if (comment_offset < position + next) {
                    comment_length = block[comment_offset];
                    if (comment_length > sizeof(entry.comment) - 1 ||
                        comment_offset + 1u + comment_length > position + next) {
                        if (indexed) {
                            set_error(error, "invalid comment length in indexed directory entry");
                            free(block);
                            return false;
                        }
                        comment_length = 0;
                    }
                    if (comment_length) {
                        memcpy(entry.comment, block + comment_offset + 1, comment_length);
                        entry.comment[comment_length] = '\0';
                    }
                }
                if (volume->large_file) {
                    size_t base = (20u + name_length + comment_length) & ~(size_t)1u;
                    size_t word;
                    uint16_t high;
                    if (base > next ||
                        !pfs3_dir_size_high(block + position + base, next - base, &word, &high)) {
                        set_error(error, "malformed large-file directory extension");
                        free(block);
                        return false;
                    }
                    entry.size |= (uint64_t)high << 32;
                }

                rc = callback(&entry, userdata);
                if (rc != 0) {
                    free(block);
                    return rc > 0;
                }
                position += next;
            }
        }
        current = anode.next;
        if (indexed && ++cycle_steps == cycle_span) {
            cycle_mark = current;
            cycle_span *= 2u;
            cycle_steps = 0u;
        }
    }

    free(block);
    return true;
}

static uint8_t index_upper(uint8_t c)
{
    if ((c >= 0x61u && c <= 0x7au) || (c >= 0xe0u && c <= 0xf6u) ||
        (c >= 0xf8u && c <= 0xfeu)) return (uint8_t)(c - 0x20u);
    return c;
}

int pfs3_index_name_compare(const char *a, const char *b)
{
    while (*a && *b) {
        int difference = (int)index_upper((uint8_t)*a++) - (int)index_upper((uint8_t)*b++);
        if (difference) return difference;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

uint32_t pfs3_index_name_hash(const uint8_t *name, size_t length)
{
    uint32_t hash = 0u;
    for (size_t i = 0; i < length; ++i) hash = hash * 33u + index_upper(name[i]);
    return hash;
}

static int name_compare(const char *a, const char *b)
{
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (ca >= 'a' && ca <= 'z') ca = (unsigned char)(ca - 32);
        if (cb >= 'a' && cb <= 'z') cb = (unsigned char)(cb - 32);
        if (ca != cb) return (int)ca - (int)cb;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

struct lookup_context {
    const char *component;
    struct pfs3_dir_entry *result;
    bool indexed;
    bool found;
};

static int lookup_callback(const struct pfs3_dir_entry *entry, void *userdata)
{
    struct lookup_context *ctx = userdata;
    if ((ctx->indexed ? pfs3_index_name_compare(entry->name, ctx->component)
                      : name_compare(entry->name, ctx->component)) == 0) {
        *ctx->result = *entry;
        ctx->found = true;
        return 1;
    }
    return 0;
}

/* Only an initial, matching Amiga volume qualifier can be discarded.
 * A colon within a slash path must never redirect an operation to root. */
char *pfs3_object_start(const struct pfs3_volume *v, char *path,
                        struct pfs3_error *error)
{
    char *colon = strchr(path, ':');
    if (!colon) return path;
    size_t n = (size_t)(colon - path);
    if (memchr(path, '/', n) || strchr(colon + 1, ':') ||
        (n && (strlen(v->root.volume_name) != n ||
               strncasecmp(path, v->root.volume_name, n)))) {
        set_error(error, "invalid colon or foreign volume in object path");
        return NULL;
    }
    return colon + 1;
}

bool pfs3_lookup_path(struct pfs3_volume *volume,
                      const char *path,
                      struct pfs3_dir_entry *entry,
                      bool *is_root,
                      struct pfs3_error *error)
{
    char copy[PFS3_MAX_PATH];
    char *cursor;
    uint32_t directory = PFS3_ANODE_ROOTDIR;
    struct pfs3_dir_entry current;
    bool have_current = false;

    if (!path || !*path || strcmp(path, "/") == 0 || strcmp(path, ":") == 0) {
        memset(entry, 0, sizeof(*entry));
        entry->type = 2;
        entry->anode = PFS3_ANODE_ROOTDIR;
        snprintf(entry->name, sizeof(entry->name), "%s", volume->root.volume_name);
        *is_root = true;
        return true;
    }
    if (strlen(path) >= sizeof(copy)) {
        set_error(error, "path is too long");
        return false;
    }
    snprintf(copy, sizeof(copy), "%s", path);
    cursor = pfs3_object_start(volume, copy, error);
    if (!cursor) return false;
    while (*cursor == '/') cursor++;

    while (*cursor) {
        char *end = cursor;
        bool had_separator;
        struct lookup_context ctx;
        while (*end && *end != '/') end++;
        had_separator = (*end == '/');
        if (had_separator) *end = '\0';
        if (!*cursor || strcmp(cursor, ".") == 0) {
            cursor = had_separator ? end + 1 : end;
            continue;
        }
        if (strcmp(cursor, "..") == 0) {
            set_error(error, "parent path components are not supported in this prototype");
            return false;
        }
        memset(&ctx, 0, sizeof(ctx));
        ctx.component = cursor;
        ctx.result = &current;
        ctx.indexed = pfs3_directory_indexing(volume);
        if (!pfs3_list_directory(volume, directory, lookup_callback, &ctx, error)) {
            return false;
        }
        if (!ctx.found) {
            set_error(error, "path component '%s' was not found", cursor);
            return false;
        }
        have_current = true;
        cursor = had_separator ? end + 1 : end;
        while (*cursor == '/') cursor++;
        if (*cursor) {
            if (!pfs3_type_is_directory(current.type)) {
                set_error(error, "'%s' is not a directory", current.name);
                return false;
            }
            directory = current.anode;
        }
    }

    if (!have_current) {
        set_error(error, "empty path");
        return false;
    }
    *entry = current;
    *is_root = false;
    return true;
}

bool pfs3_extract_file(struct pfs3_volume *volume,
                       const struct pfs3_dir_entry *entry,
                       const char *output_path,
                       struct pfs3_error *error)
{
    FILE *out;
    uint8_t *block;
    uint64_t remaining = entry->size;
    uint32_t current = entry->anode;
    uint32_t chain_steps = 0;

    if (!pfs3_type_is_file(entry->type)) {
        set_error(error, "'%s' is not a regular file", entry->name);
        return false;
    }
    out = fopen(output_path, "wb");
    if (!out) {
        set_error(error, "cannot create '%s': %s", output_path, strerror(errno));
        return false;
    }
    block = malloc(volume->fs_block_size);
    if (!block) {
        set_error(error, "out of memory extracting file");
        fclose(out);
        remove(output_path);
        return false;
    }

    while (remaining > 0) {
        struct pfs3_anode anode;
        uint32_t offset;
        if (!current || ++chain_steps > MAX_CHAIN_STEPS) {
            set_error(error, "file anode chain ended early or is cyclic");
            goto fail;
        }
        if (!get_anode(volume, current, &anode, error)) {
            goto fail;
        }
        if (!anode.clustersize || anode.block_number == 0xffffffffu) {
            set_error(error, "file anode %" PRIu32 " is uninitialised", current);
            goto fail;
        }
        for (offset = 0; offset < anode.clustersize && remaining > 0; ++offset) {
            size_t to_write = remaining < volume->fs_block_size ? (size_t)remaining : volume->fs_block_size;
            if (!volume_read_blocks(volume, anode.block_number + offset, 1, block, error)) {
                goto fail;
            }
            if (fwrite(block, 1, to_write, out) != to_write) {
                set_error(error, "write failed for '%s': %s", output_path, strerror(errno));
                goto fail;
            }
            remaining -= to_write;
        }
        if (anode.next == current) {
            set_error(error, "self-referencing file anode %" PRIu32, current);
            goto fail;
        }
        current = anode.next;
    }

    if (fflush(out) != 0 || fclose(out) != 0) {
        set_error(error, "flush/close failed for '%s': %s", output_path, strerror(errno));
        free(block);
        remove(output_path);
        return false;
    }
    free(block);
    return true;

fail:
    free(block);
    fclose(out);
    remove(output_path);
    return false;
}


bool pfs3_validate_file(struct pfs3_volume *volume,
                        const struct pfs3_dir_entry *entry,
                        struct pfs3_error *error)
{
    uint8_t *block;
    uint64_t remaining;
    uint32_t current;
    uint32_t chain_steps = 0;

    if (!volume || !entry) {
        set_error(error, "invalid file validation request");
        return false;
    }
    if (!pfs3_type_is_file(entry->type)) {
        set_error(error, "'%s' is not a regular file", entry->name);
        return false;
    }

    remaining = entry->size;
    current = entry->anode;
    block = malloc(volume->fs_block_size);
    if (!block) {
        set_error(error, "out of memory validating file");
        return false;
    }

    while (remaining > 0) {
        struct pfs3_anode anode;
        uint32_t offset;
        if (!current || ++chain_steps > MAX_CHAIN_STEPS) {
            set_error(error, "file '%s' anode chain ended early or is cyclic", entry->name);
            free(block);
            return false;
        }
        if (!get_anode(volume, current, &anode, error)) {
            free(block);
            return false;
        }
        if (!anode.clustersize || anode.block_number == 0xffffffffu) {
            set_error(error, "file '%s' anode %" PRIu32 " is uninitialised",
                      entry->name, current);
            free(block);
            return false;
        }
        for (offset = 0; offset < anode.clustersize && remaining > 0; ++offset) {
            size_t consumed = remaining < volume->fs_block_size
                            ? (size_t)remaining : volume->fs_block_size;
            if (!volume_read_blocks(volume, anode.block_number + offset, 1, block, error)) {
                free(block);
                return false;
            }
            remaining -= consumed;
        }
        if (anode.next == current) {
            set_error(error, "self-referencing file anode %" PRIu32, current);
            free(block);
            return false;
        }
        current = anode.next;
    }

    free(block);
    return true;
}

const char *pfs3_type_name(int8_t type)
{
    switch (type) {
        case 2: return "dir";
        case 3: return "softlink";
        case 4: return "linkdir";
        case -3: return "file";
        case -4: return "linkfile";
        case -5: return "pipe";
        case -16: return "rollover";
        default: return type > 0 ? "dir-like" : "file-like";
    }
}

bool pfs3_type_is_directory(int8_t type)
{
    return type == 2 || type == 4;
}

bool pfs3_type_is_file(int8_t type)
{
    return type == -3 || type == -4 || type == -16;
}
