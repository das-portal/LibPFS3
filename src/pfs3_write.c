#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L

#include "pfs3_internal.h"
#include <fcntl.h>
#include <sys/file.h>

#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define LAB_MARKER 0x4c414231u
#define ID_DBLK 0x4442u
#define ID_ABLK 0x4142u
#define ID_IBLK 0x4942u
#define ID_SBLK 0x5342u
#define ID_BMBLK 0x424du
#define ID_BMIBLK 0x4d49u
#define ID_EXT 0x4558u
#define EXT_POSTPONED_OP_OFFSET 28u
#define EXT_INDEX_EPOCH_OFFSET 340u
#define ROOT_BLOCK_NUMBER 2u
#define ST_FILE ((int8_t)-3)
#define ST_DIR ((int8_t)2)
#define MAX_CHAIN_STEPS 1000000u
#define MAX_EXTRA_BYTES 34u
#define LAB_FS_BLOCK 512u
#define LAB_RESERVED_BLOCK 1024u
#define LAB_RESERVED_CLUSTER 2u
#define LAB_FIRST_RESERVED 2u
#define LAB_LAST_RESERVED 127u
#define LAB_NUM_RESERVED 63u
#define LAB_MIN_SIZE (8ull * 1024ull * 1024ull)
#define LAB_MAX_SIZE (900ull * 1024ull * 1024ull)

struct pfs3_anode_value {
    uint32_t clustersize;
    uint32_t blocknr;
    uint32_t next;
};

struct pfs3_record {
    int8_t type;
    uint32_t anode;
    uint64_t size;
    uint16_t day;
    uint16_t minute;
    uint16_t tick;
    uint8_t protection;
    char name[PFS3_MAX_NAME + 1u];
    char comment[256];
    uint8_t extra[MAX_EXTRA_BYTES];
    size_t extra_len;
};

struct pfs3_dir_block_ref {
    uint32_t anode;
    uint32_t blocknr;
    uint32_t datestamp;
    size_t first_record;
    size_t record_count;
    uint16_t tag;
    bool indexed;
};

struct pfs3_directory {
    uint32_t anode;
    uint32_t parent;
    bool indexing;
    struct pfs3_dir_block_ref *blocks;
    size_t block_count;
    size_t block_capacity;
    struct pfs3_record *records;
    size_t count;
    size_t capacity;
};

struct pfs3_extent {
    uint32_t anode;
    uint32_t start;
    uint32_t count;
};

struct pfs3_chain {
    struct pfs3_extent *items;
    size_t count;
    size_t capacity;
    uint32_t total_blocks;
};

struct u32set {
    uint32_t *keys;
    uint8_t *used;
    size_t capacity;
    size_t count;
};

static bool u32set_add(struct u32set *, uint32_t, bool *, struct pfs3_error *);
static void u32set_reset(struct u32set *);

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 2, 3)))
#endif
static void werror(struct pfs3_error *error, const char *fmt, ...)
{
    va_list ap;
    if (!error) return;
    va_start(ap, fmt);
    vsnprintf(error->message, sizeof(error->message), fmt, ap);
    va_end(ap);
}

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t rd32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void wr16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)(value >> 8);
    p[1] = (uint8_t)value;
}

static void wr32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)(value >> 24);
    p[1] = (uint8_t)(value >> 16);
    p[2] = (uint8_t)(value >> 8);
    p[3] = (uint8_t)value;
}

static bool io_at(struct pfs3_image *image, uint64_t offset, void *buffer,
                  size_t length, bool write, struct pfs3_error *error)
{
    return write ? pfs3_storage_write(image, offset, buffer, length, error)
                 : pfs3_storage_read(image, offset, buffer, length, error);
}

static bool volume_io(const struct pfs3_volume *volume, uint64_t relative,
                      void *buffer, size_t length, bool write,
                      struct pfs3_error *error)
{
    uint64_t absolute;
    if (relative > volume->partition.size_bytes ||
        length > volume->partition.size_bytes - relative) {
        werror(error, "I/O outside selected PFS3 partition");
        return false;
    }
    absolute = volume->partition.offset_bytes + relative;
    if (absolute < volume->partition.offset_bytes) {
        werror(error, "partition offset overflow");
        return false;
    }
    return io_at(volume->image, absolute, buffer, length, write, error);
}

static bool fs_blocks_io(struct pfs3_volume *volume, uint32_t block,
                         uint32_t count, void *buffer, bool write,
                         struct pfs3_error *error)
{
    uint64_t relative = (uint64_t)block * volume->fs_block_size;
    uint64_t bytes = (uint64_t)count * volume->fs_block_size;
    if (bytes > SIZE_MAX) {
        werror(error, "block I/O is too large");
        return false;
    }
    return volume_io(volume, relative, buffer, (size_t)bytes, write, error);
}

static bool reserved_io(struct pfs3_volume *volume, uint32_t block,
                        void *buffer, bool write, struct pfs3_error *error)
{
    if (block < volume->root.first_reserved || !volume->reserved_cluster ||
        (uint64_t)block + volume->reserved_cluster > (uint64_t)volume->root.last_reserved + 1u ||
        (block - volume->root.first_reserved) % volume->reserved_cluster != 0u) {
        werror(error, "block %" PRIu32 " is outside the aligned PFS3 reserved area", block);
        return false;
    }
    return fs_blocks_io(volume, block, volume->reserved_cluster,
                        buffer, write, error);
}

static size_t root_cluster_bytes(const struct pfs3_volume *volume)
{
    return (size_t)volume->root.root_cluster_blocks * volume->fs_block_size;
}

static bool root_cluster_io(struct pfs3_volume *volume, void *buffer,
                            bool write, struct pfs3_error *error)
{
    return fs_blocks_io(volume, ROOT_BLOCK_NUMBER,
                        volume->root.root_cluster_blocks,
                        buffer, write, error);
}

static bool require_supported(const struct pfs3_volume *volume,
                              struct pfs3_error *error)
{
    if (!volume || !volume->image) {
        werror(error, "volume is not open");
        return false;
    }
    if (!pfs3_file_size_limit(volume)) {
        werror(error, "unsupported PFS3 file-size format");
        return false;
    }
    if (!(volume->root.options & PFS3_MODE_HARDDISK) ||
        volume->fs_block_size < 512u || volume->reserved_block_size < 512u ||
        volume->reserved_block_size > 4096u ||
        (volume->root.disk_type == PFS3_ID_PFS1 && volume->reserved_block_size > 1024u) ||
        volume->reserved_block_size % volume->fs_block_size != 0u ||
        root_cluster_bytes(volume) < 524u ||
        volume->root.disksize_blocks > volume->partition.size_bytes / volume->fs_block_size ||
        volume->root.last_reserved >= volume->root.disksize_blocks ||
        volume->root.first_reserved > volume->root.last_reserved ||
        volume->root.blocks_free > volume->root.disksize_blocks - volume->root.last_reserved - 1u) {
        werror(error, "invalid PFS3 write geometry");
        return false;
    }
    return true;
}

bool pfs3_volume_write_supported(const struct pfs3_volume *volume,
                                 struct pfs3_error *error)
{
    if (!volume || !volume->image || !volume->image->writable) {
        werror(error, "write operation requires pfs3_image_open_rw()");
        return false;
    }
    if (!require_supported(volume, error)) return false;
    if (pfs3_directory_indexing(volume)) {
        uint8_t extension_header[EXT_POSTPONED_OP_OFFSET + 4u];
        uint64_t offset = (uint64_t)volume->root.extension_block * volume->fs_block_size;
        if (!volume_io(volume, offset, extension_header,
                       sizeof(extension_header), false, error)) return false;
        if (rd16(extension_header) != ID_EXT ||
            rd32(extension_header + EXT_POSTPONED_OP_OFFSET)) {
            werror(error, "indexed PFS3 root extension is invalid or requires native recovery");
            return false;
        }
    }
    return true;
}

static bool require_writable(const struct pfs3_volume *volume,
                             struct pfs3_error *error)
{
    return pfs3_volume_write_supported(volume, error);
}

static bool file_block_count(const struct pfs3_volume *volume, uint64_t size,
                             uint32_t *blocks, struct pfs3_error *error)
{
    uint32_t block_size = volume->fs_block_size;
    uint64_t count = size / block_size + (size % block_size != 0u);
    if (size > pfs3_file_size_limit(volume) || count > UINT32_MAX) {
        werror(error, "file size exceeds the PFS3 format limit");
        return false;
    }
    *blocks = (uint32_t)count;
    return true;
}

static void amiga_now(uint16_t *day, uint16_t *minute, uint16_t *tick)
{
    time_t now = time(NULL);
    const time_t amiga_epoch = (time_t)252460800;
    time_t elapsed = now > amiga_epoch ? now - amiga_epoch : 0;
    *day = (uint16_t)((uint64_t)elapsed / 86400u);
    elapsed %= 86400;
    *minute = (uint16_t)(elapsed / 60);
    *tick = (uint16_t)((elapsed % 60) * 50);
}

static bool index_block_number(struct pfs3_volume *volume, uint32_t sequence,
                               uint32_t *block_number,
                               struct pfs3_error *error)
{
    if (!volume->super_index) {
        if (sequence >= 99u || !volume->small_index_blocks[sequence]) {
            werror(error, "anode index sequence %" PRIu32 " is unallocated", sequence);
            return false;
        }
        *block_number = volume->small_index_blocks[sequence];
        return true;
    }
    {
        uint32_t super_sequence = sequence / volume->indexes_per_block;
        uint32_t super_offset = sequence % volume->indexes_per_block;
        uint32_t super_block_number;
        uint8_t *block;
        bool ok = false;
        if (super_sequence >= 16u ||
            !(super_block_number = volume->super_index_blocks[super_sequence])) {
            werror(error, "super-index sequence %" PRIu32 " is unallocated", super_sequence);
            return false;
        }
        block = malloc(volume->reserved_block_size);
        if (!block) {
            werror(error, "out of memory reading super-index block");
            return false;
        }
        if (reserved_io(volume, super_block_number, block, false, error) &&
            rd16(block) == ID_SBLK &&
            12u + (uint64_t)super_offset * 4u + 4u <= volume->reserved_block_size) {
            *block_number = rd32(block + 12u + (size_t)super_offset * 4u);
            ok = *block_number != 0u;
        }
        if (!ok && !error->message[0]) {
            werror(error, "invalid or empty super-index entry");
        }
        free(block);
        return ok;
    }
}

static bool anode_location(struct pfs3_volume *volume, uint32_t number,
                           uint32_t *anode_block, size_t *offset,
                           struct pfs3_error *error)
{
    uint32_t sequence;
    uint32_t anode_offset;
    uint32_t index_sequence;
    uint32_t index_offset;
    uint32_t index_block;
    uint8_t *block;

    if (volume->split_anodes) {
        sequence = number >> 16;
        anode_offset = number & 0xffffu;
    } else {
        sequence = number / volume->anodes_per_block;
        anode_offset = number % volume->anodes_per_block;
    }
    if (anode_offset >= volume->anodes_per_block) {
        werror(error, "anode offset %" PRIu32 " exceeds block capacity", anode_offset);
        return false;
    }
    index_sequence = sequence / volume->indexes_per_block;
    index_offset = sequence % volume->indexes_per_block;
    if (!index_block_number(volume, index_sequence, &index_block, error)) return false;

    block = malloc(volume->reserved_block_size);
    if (!block) {
        werror(error, "out of memory resolving anode");
        return false;
    }
    if (!reserved_io(volume, index_block, block, false, error) ||
        rd16(block) != ID_IBLK ||
        12u + (uint64_t)index_offset * 4u + 4u > volume->reserved_block_size) {
        free(block);
        if (!error->message[0]) werror(error, "invalid anode index block");
        return false;
    }
    *anode_block = rd32(block + 12u + (size_t)index_offset * 4u);
    free(block);
    if (!*anode_block) {
        werror(error, "anode block for %" PRIu32 " is unallocated", number);
        return false;
    }
    *offset = 16u + (size_t)anode_offset * 12u;
    if (*offset + 12u > volume->reserved_block_size) {
        werror(error, "anode offset lies outside its block");
        return false;
    }
    return true;
}

static bool anode_get(struct pfs3_volume *volume, uint32_t number,
                      struct pfs3_anode_value *value,
                      struct pfs3_error *error)
{
    uint32_t block_number;
    size_t offset;
    uint8_t *block;
    if (!anode_location(volume, number, &block_number, &offset, error)) return false;
    block = malloc(volume->reserved_block_size);
    if (!block) {
        werror(error, "out of memory reading anode");
        return false;
    }
    if (!reserved_io(volume, block_number, block, false, error) ||
        rd16(block) != ID_ABLK) {
        free(block);
        if (!error->message[0]) werror(error, "invalid anode block");
        return false;
    }
    value->clustersize = rd32(block + offset);
    value->blocknr = rd32(block + offset + 4u);
    value->next = rd32(block + offset + 8u);
    free(block);
    return true;
}

static bool anode_set(struct pfs3_volume *volume, uint32_t number,
                      const struct pfs3_anode_value *value,
                      struct pfs3_error *error)
{
    uint32_t block_number;
    size_t offset;
    uint8_t *block;
    bool ok;
    if (!anode_location(volume, number, &block_number, &offset, error)) return false;
    block = malloc(volume->reserved_block_size);
    if (!block) {
        werror(error, "out of memory writing anode");
        return false;
    }
    if (!reserved_io(volume, block_number, block, false, error) ||
        rd16(block) != ID_ABLK) {
        free(block);
        if (!error->message[0]) werror(error, "invalid anode block");
        return false;
    }
    wr32(block + offset, value->clustersize);
    wr32(block + offset + 4u, value->blocknr);
    wr32(block + offset + 8u, value->next);
    wr32(block + 4u, volume->root.datestamp + 1u);
    ok = reserved_io(volume, block_number, block, true, error);
    free(block);
    return ok;
}

static uint32_t reserved_cluster_count(const struct pfs3_volume *volume)
{
    if (volume->root.last_reserved < volume->root.first_reserved ||
        !volume->reserved_cluster) return 0u;
    return (volume->root.last_reserved - volume->root.first_reserved + 1u) /
           volume->reserved_cluster;
}

static bool reserved_bitmap_bit(struct pfs3_volume *volume, uint32_t index,
                                bool *free_bit, struct pfs3_error *error)
{
    size_t bytes = root_cluster_bytes(volume);
    size_t offset = 512u + 12u + (size_t)(index / 32u) * 4u;
    uint8_t *root;
    uint32_t value;
    if (index >= reserved_cluster_count(volume) || offset + 4u > bytes) {
        werror(error, "reserved bitmap index %" PRIu32 " is outside root cluster", index);
        return false;
    }
    root = malloc(bytes);
    if (!root) {
        werror(error, "out of memory reading reserved bitmap");
        return false;
    }
    if (!root_cluster_io(volume, root, false, error) || rd16(root + 512u) != ID_BMBLK) {
        free(root);
        if (!error->message[0]) werror(error, "invalid reserved bitmap");
        return false;
    }
    value = rd32(root + offset);
    *free_bit = (value & (0x80000000u >> (index % 32u))) != 0u;
    free(root);
    return true;
}

static bool reserved_set_free(struct pfs3_volume *volume, uint32_t block_number,
                              bool free_bit, struct pfs3_error *error)
{
    uint32_t index;
    uint32_t current;
    size_t bytes = root_cluster_bytes(volume);
    size_t offset;
    uint8_t *root;
    uint32_t value;
    uint32_t mask;
    if (block_number < volume->root.first_reserved ||
        block_number > volume->root.last_reserved ||
        (block_number - volume->root.first_reserved) % volume->reserved_cluster != 0u) {
        werror(error, "invalid reserved block %" PRIu32, block_number);
        return false;
    }
    index = (block_number - volume->root.first_reserved) / volume->reserved_cluster;
    offset = 512u + 12u + (size_t)(index / 32u) * 4u;
    if (offset + 4u > bytes) {
        werror(error, "reserved bitmap lies outside root cluster");
        return false;
    }
    root = malloc(bytes);
    if (!root) {
        werror(error, "out of memory updating reserved bitmap");
        return false;
    }
    if (!root_cluster_io(volume, root, false, error) || rd16(root + 512u) != ID_BMBLK) {
        free(root);
        if (!error->message[0]) werror(error, "invalid reserved bitmap");
        return false;
    }
    value = rd32(root + offset);
    mask = 0x80000000u >> (index % 32u);
    current = (value & mask) != 0u ? 1u : 0u;
    if (current == (free_bit ? 1u : 0u)) {
        free(root);
        werror(error, "reserved block %" PRIu32 " is already %s",
               block_number, free_bit ? "free" : "allocated");
        return false;
    }
    if (free_bit) {
        value |= mask;
        if (volume->root.reserved_free == UINT32_MAX) {
            free(root);
            werror(error, "reserved free counter overflow");
            return false;
        }
        volume->root.reserved_free++;
    } else {
        value &= ~mask;
        if (volume->root.reserved_free == 0u) {
            free(root);
            werror(error, "reserved free counter underflow");
            return false;
        }
        volume->root.reserved_free--;
    }
    volume->root.datestamp++;
    wr32(root + offset, value);
    wr32(root + 8u, volume->root.datestamp);
    wr32(root + 60u, volume->root.reserved_free);
    if (!root_cluster_io(volume, root, true, error)) {
        free(root);
        return false;
    }
    free(root);
    return true;
}

static bool reserved_alloc(struct pfs3_volume *volume, uint32_t *block_number,
                           struct pfs3_error *error)
{
    uint32_t count = reserved_cluster_count(volume);
    uint32_t index;
    bool free_bit;
    if (!count || volume->root.reserved_free == 0u) {
        werror(error, "no free reserved blocks");
        return false;
    }
    for (index = 0u; index < count; ++index) {
        if (!reserved_bitmap_bit(volume, index, &free_bit, error)) return false;
        if (free_bit) {
            *block_number = volume->root.first_reserved + index * volume->reserved_cluster;
            return reserved_set_free(volume, *block_number, false, error);
        }
    }
    werror(error, "reserved bitmap has no allocatable block");
    return false;
}

static bool create_anode_block(struct pfs3_volume *volume,
                               uint32_t index_block_number_value,
                               uint32_t index_sequence,
                               uint32_t index_offset,
                               uint32_t *anode_number,
                               struct pfs3_error *error)
{
    uint8_t *index_block = malloc(volume->reserved_block_size);
    uint8_t *anode_block = calloc(volume->reserved_block_size, 1u);
    uint32_t new_block = 0u;
    uint32_t sequence = index_sequence * volume->indexes_per_block + index_offset;
    uint32_t first_offset = sequence == 0u ? PFS3_ANODE_ROOTDIR + 1u : 0u;
    struct pfs3_error ignored = {{0}};

    if (!index_block || !anode_block) {
        free(index_block);
        free(anode_block);
        werror(error, "out of memory creating anode block");
        return false;
    }
    if (first_offset >= volume->anodes_per_block) {
        free(index_block);
        free(anode_block);
        werror(error, "anode block has no user slots");
        return false;
    }
    if (!reserved_io(volume, index_block_number_value, index_block, false, error) ||
        rd16(index_block) != ID_IBLK ||
        12u + (uint64_t)index_offset * 4u + 4u > volume->reserved_block_size ||
        rd32(index_block + 12u + (size_t)index_offset * 4u) != 0u) {
        free(index_block);
        free(anode_block);
        if (!error->message[0]) werror(error, "anode index slot is unavailable");
        return false;
    }
    if (!reserved_alloc(volume, &new_block, error)) {
        free(index_block);
        free(anode_block);
        return false;
    }
    wr16(anode_block, ID_ABLK);
    wr32(anode_block + 4u, volume->root.datestamp + 1u);
    wr32(anode_block + 8u, sequence);
    wr32(anode_block + 16u + (size_t)first_offset * 12u + 4u, 0xffffffffu);
    if (!reserved_io(volume, new_block, anode_block, true, error)) goto fail;
    wr32(index_block + 12u + (size_t)index_offset * 4u, new_block);
    wr32(index_block + 4u, volume->root.datestamp + 1u);
    if (!reserved_io(volume, index_block_number_value, index_block, true, error)) goto fail;
    *anode_number = volume->split_anodes
                  ? ((sequence << 16) | first_offset)
                  : sequence * volume->anodes_per_block + first_offset;
    free(index_block);
    free(anode_block);
    return true;
fail:
    (void)reserved_set_free(volume, new_block, true, &ignored);
    free(index_block);
    free(anode_block);
    return false;
}

static bool scan_anode_sequence(struct pfs3_volume *volume,
                                uint32_t sequence,
                                uint8_t *index_block,
                                uint8_t *anode_block,
                                uint32_t *number,
                                uint32_t *grow_index_block,
                                uint32_t *grow_index_sequence,
                                uint32_t *grow_index_offset,
                                bool *have_grow_slot,
                                struct pfs3_error *error)
{
    uint32_t index_sequence = sequence / volume->indexes_per_block;
    uint32_t index_offset = sequence % volume->indexes_per_block;
    uint32_t index_block_number_value;
    uint32_t anode_block_number;
    uint32_t offset;

    if (!index_block_number(volume, index_sequence,
                            &index_block_number_value, error)) return false;
    if (!reserved_io(volume, index_block_number_value, index_block, false, error) ||
        rd16(index_block) != ID_IBLK) return false;
    anode_block_number = rd32(index_block + 12u + (size_t)index_offset * 4u);
    if (!anode_block_number) {
        if (!*have_grow_slot) {
            *have_grow_slot = true;
            *grow_index_block = index_block_number_value;
            *grow_index_sequence = index_sequence;
            *grow_index_offset = index_offset;
        }
        return true;
    }
    if (!reserved_io(volume, anode_block_number, anode_block, false, error) ||
        rd16(anode_block) != ID_ABLK) return false;
    for (offset = 0u; offset < volume->anodes_per_block; ++offset) {
        size_t position = 16u + (size_t)offset * 12u;
        uint32_t candidate = volume->split_anodes
                           ? ((sequence << 16) | offset)
                           : sequence * volume->anodes_per_block + offset;
        if (candidate <= PFS3_ANODE_ROOTDIR) continue;
        if (rd32(anode_block + position) == 0u &&
            rd32(anode_block + position + 4u) == 0u &&
            rd32(anode_block + position + 8u) == 0u) {
            wr32(anode_block + position + 4u, 0xffffffffu);
            wr32(anode_block + 4u, volume->root.datestamp + 1u);
            if (!reserved_io(volume, anode_block_number,
                             anode_block, true, error)) return false;
            *number = candidate;
            volume->anode_roving_sequence = sequence;
            volume->anode_roving_valid = true;
            return true;
        }
    }
    return true;
}

static bool anode_alloc(struct pfs3_volume *volume, uint32_t *number,
                        struct pfs3_error *error)
{
    uint8_t *index_block = malloc(volume->reserved_block_size);
    uint8_t *anode_block = malloc(volume->reserved_block_size);
    uint32_t grow_index_block = 0u;
    uint32_t grow_index_sequence = 0u;
    uint32_t grow_index_offset = 0u;
    bool have_grow_slot = false;
    uint32_t index_block_count = 0u;
    uint32_t max_sequences;
    uint32_t start_sequence;
    uint32_t step;

    if (!index_block || !anode_block) {
        free(index_block);
        free(anode_block);
        werror(error, "out of memory allocating anode");
        return false;
    }

    /* Count the currently addressable index blocks once.  Real PFS3 volumes
     * keep an anode roving sequence in the root extension; starting there
     * avoids rescanning thousands of full anodes for every small file. */
    while (index_block_count < 100000u) {
        uint32_t ignored;
        struct pfs3_error probe = {{0}};
        if (!index_block_number(volume, index_block_count, &ignored, &probe)) break;
        index_block_count++;
    }
    if (!index_block_count) {
        free(index_block);
        free(anode_block);
        werror(error, "no anode index blocks are available");
        return false;
    }
    if (index_block_count > UINT32_MAX / volume->indexes_per_block) {
        free(index_block);
        free(anode_block);
        werror(error, "anode sequence range overflow");
        return false;
    }
    max_sequences = index_block_count * volume->indexes_per_block;
    start_sequence = volume->anode_roving_valid
                   ? volume->anode_roving_sequence % max_sequences : 0u;

    for (step = 0u; step < max_sequences; ++step) {
        uint32_t sequence = (start_sequence + step) % max_sequences;
        uint32_t before = *number;
        if (!scan_anode_sequence(volume, sequence, index_block, anode_block,
                                 number, &grow_index_block,
                                 &grow_index_sequence, &grow_index_offset,
                                 &have_grow_slot, error)) goto fail;
        if (*number != before) {
            free(index_block);
            free(anode_block);
            return true;
        }
    }
    free(index_block);
    free(anode_block);
    if (have_grow_slot) {
        bool ok = create_anode_block(volume, grow_index_block,
                                     grow_index_sequence, grow_index_offset,
                                     number, error);
        if (ok) {
            volume->anode_roving_sequence =
                grow_index_sequence * volume->indexes_per_block + grow_index_offset;
            volume->anode_roving_valid = true;
        }
        return ok;
    }
    werror(error, "anode growth requires creation of a new index block");
    return false;
fail:
    free(index_block);
    free(anode_block);
    return false;
}

static bool anode_free(struct pfs3_volume *volume, uint32_t number,
                       struct pfs3_error *error)
{
    const struct pfs3_anode_value zero = {0u, 0u, 0u};
    if (number <= PFS3_ANODE_ROOTDIR) {
        werror(error, "refusing to free reserved/root anode");
        return false;
    }
    return anode_set(volume, number, &zero, error);
}

static bool bitmap_block_location(struct pfs3_volume *volume, uint32_t sequence,
                                  uint32_t *block_number,
                                  struct pfs3_error *error)
{
    uint32_t index_sequence = sequence / volume->indexes_per_block;
    uint32_t index_offset = sequence % volume->indexes_per_block;
    size_t root_bytes = root_cluster_bytes(volume);
    size_t root_offset = 96u + (size_t)index_sequence * 4u;
    uint8_t *root;
    uint8_t *index_block;
    uint32_t bitmap_index_block;
    bool ok = false;

    if (root_offset + 4u > (volume->super_index ? 512u : 116u) || root_offset + 4u > root_bytes) {
        werror(error, "bitmap index sequence %" PRIu32 " exceeds root capacity",
               index_sequence);
        return false;
    }
    root = malloc(512u);
    index_block = malloc(volume->reserved_block_size);
    if (!root || !index_block) {
        free(root);
        free(index_block);
        werror(error, "out of memory resolving bitmap block");
        return false;
    }
    /* Only the first sector contains bitmap index pointers. */
    if (!volume_io(volume, (uint64_t)ROOT_BLOCK_NUMBER * volume->fs_block_size,
                   root, 512u, false, error)) goto out;
    bitmap_index_block = rd32(root + root_offset);
    if (!bitmap_index_block ||
        !reserved_io(volume, bitmap_index_block, index_block, false, error) ||
        rd16(index_block) != ID_BMIBLK ||
        12u + (uint64_t)index_offset * 4u + 4u > volume->reserved_block_size) {
        if (!error->message[0]) werror(error, "invalid bitmap index block");
        goto out;
    }
    *block_number = rd32(index_block + 12u + (size_t)index_offset * 4u);
    ok = *block_number != 0u;
    if (!ok) werror(error, "bitmap block sequence %" PRIu32 " is unallocated", sequence);
out:
    free(root);
    free(index_block);
    return ok;
}

struct bitmap_cache {
    uint32_t sequence;
    uint32_t block_number;
    uint8_t bytes[4096];
};

static bool bitmap_load(struct pfs3_volume *volume, uint32_t sequence,
                        struct bitmap_cache *cache, struct pfs3_error *error)
{
    if (cache->block_number && cache->sequence == sequence) return true;
    if (!bitmap_block_location(volume, sequence, &cache->block_number, error) ||
        !reserved_io(volume, cache->block_number, cache->bytes, false, error) ||
        rd16(cache->bytes) != ID_BMBLK) {
        if (!error || !error->message[0]) werror(error, "invalid data bitmap block");
        return false;
    }
    cache->sequence = sequence;
    return true;
}

static bool bitmap_get(struct pfs3_volume *volume, struct bitmap_cache *cache,
                       uint32_t data_block, bool *free_bit, struct pfs3_error *error)
{
    uint32_t data_start = volume->root.last_reserved + 1u;
    uint32_t bits_per = volume->indexes_per_block * 32u;

    if (data_block < data_start || data_block >= volume->root.disksize_blocks) {
        werror(error, "data block %" PRIu32 " is outside data area", data_block);
        return false;
    }
    uint32_t relative = data_block - data_start;
    uint32_t bit = relative % bits_per;
    if (!bitmap_load(volume, relative / bits_per, cache, error)) return false;
    *free_bit = (cache->bytes[12u + bit / 8u] & (0x80u >> (bit % 8u))) != 0u;
    return true;
}

static bool bitmap_set_range(struct pfs3_volume *volume, uint32_t first,
                             uint32_t count, bool free_bit, struct pfs3_error *error)
{
    struct bitmap_cache cache = {0};
    uint32_t data_start = volume->root.last_reserved + 1u;
    uint32_t bits_per = volume->indexes_per_block * 32u;
    if (!count) return true;
    if (first < data_start || (uint64_t)first + count > volume->root.disksize_blocks) {
        werror(error, "extent is outside the PFS3 data area");
        return false;
    }
    for (uint32_t relative = first - data_start; count;) {
        uint32_t bit = relative % bits_per;
        uint32_t take = bits_per - bit < count ? bits_per - bit : count;
        if (!bitmap_load(volume, relative / bits_per, &cache, error)) return false;
        for (uint32_t end = bit + take; bit < end; ++bit) {
            uint8_t *byte = cache.bytes + 12u + bit / 8u;
            uint8_t mask = (uint8_t)(0x80u >> (bit % 8u));
            if (((*byte & mask) != 0u) == free_bit) {
                werror(error, "data bitmap range is already %s",
                       free_bit ? "free" : "allocated");
                return false;
            }
            *byte ^= mask;
        }
        wr32(cache.bytes + 4u, volume->root.datestamp + 1u);
        if (!reserved_io(volume, cache.block_number, cache.bytes, true, error)) return false;
        relative += take;
        count -= take;
    }
    return true;
}

static bool root_update_free(struct pfs3_volume *volume, int64_t delta,
                             uint32_t roving, struct pfs3_error *error)
{
    size_t bytes = root_cluster_bytes(volume);
    uint8_t *root = malloc(bytes);
    uint64_t value;
    if (!root) {
        werror(error, "out of memory updating root block");
        return false;
    }
    if (!root_cluster_io(volume, root, false, error)) {
        free(root);
        return false;
    }
    value = rd32(root + 68u);
    if (delta < 0 && value < (uint64_t)(-delta)) {
        free(root);
        werror(error, "free block counter underflow");
        return false;
    }
    value = (uint64_t)((int64_t)value + delta);
    if (value > UINT32_MAX) {
        free(root);
        werror(error, "free block counter overflow");
        return false;
    }
    volume->root.blocks_free = (uint32_t)value;
    volume->root.roving = roving;
    volume->root.datestamp++;
    wr32(root + 8u, volume->root.datestamp);
    wr32(root + 68u, volume->root.blocks_free);
    wr32(root + 76u, roving / 32u);
    if (!root_cluster_io(volume, root, true, error)) {
        free(root);
        return false;
    }
    free(root);
    return true;
}

static void chain_reset(struct pfs3_chain *chain)
{
    free(chain->items);
    memset(chain, 0, sizeof(*chain));
}

static bool chain_push(struct pfs3_chain *chain, uint32_t anode,
                       uint32_t start, uint32_t count,
                       struct pfs3_error *error)
{
    if (chain->count == chain->capacity) {
        size_t next_capacity = chain->capacity ? chain->capacity * 2u : 8u;
        struct pfs3_extent *next;
        if (next_capacity < chain->capacity ||
            next_capacity > SIZE_MAX / sizeof(*next)) {
            werror(error, "extent chain is too large");
            return false;
        }
        next = realloc(chain->items, next_capacity * sizeof(*next));
        if (!next) {
            werror(error, "out of memory building extent chain");
            return false;
        }
        chain->items = next;
        chain->capacity = next_capacity;
    }
    if (UINT32_MAX - chain->total_blocks < count) {
        werror(error, "extent chain block count overflow");
        return false;
    }
    chain->items[chain->count].anode = anode;
    chain->items[chain->count].start = start;
    chain->items[chain->count].count = count;
    chain->count++;
    chain->total_blocks += count;
    return true;
}

static bool chain_load(struct pfs3_volume *volume, uint32_t head,
                       struct pfs3_chain *chain, struct pfs3_error *error)
{
    uint32_t current = head;
    uint32_t steps = 0u;
    chain_reset(chain);
    while (current) {
        struct pfs3_anode_value value;
        if (++steps > MAX_CHAIN_STEPS || !anode_get(volume, current, &value, error)) {
            chain_reset(chain);
            return false;
        }
        if ((value.clustersize == 0u && value.blocknr != 0xffffffffu && value.blocknr != 0u) ||
            (value.clustersize != 0u &&
             (value.blocknr <= volume->root.last_reserved ||
              (uint64_t)value.blocknr + value.clustersize > volume->root.disksize_blocks))) {
            werror(error, "invalid anode geometry in chain at %" PRIu32, current);
            chain_reset(chain);
            return false;
        }
        if (!chain_push(chain, current, value.blocknr, value.clustersize, error)) {
            chain_reset(chain);
            return false;
        }
        if (value.next == current) {
            werror(error, "self-referencing anode %" PRIu32, current);
            chain_reset(chain);
            return false;
        }
        current = value.next;
    }
    if (!chain->count) {
        werror(error, "empty anode chain");
        return false;
    }
    return true;
}

static bool chain_release(struct pfs3_volume *volume, struct pfs3_chain *chain,
                          bool clear_head, bool update_count,
                          struct pfs3_error *error)
{
    uint64_t total = 0u;
    size_t index;
    for (index = 0u; index < chain->count; ++index) {
        if (!bitmap_set_range(volume, chain->items[index].start,
                              chain->items[index].count, true, error)) return false;
        total += chain->items[index].count;
    }
    for (index = chain->count; index-- > 0u;) {
        if (index == 0u && !clear_head) continue;
        if (!anode_free(volume, chain->items[index].anode, error)) return false;
    }
    if (update_count && total) {
        if (total > INT64_MAX ||
            !root_update_free(volume, (int64_t)total,
                              chain->items[0].start - (volume->root.last_reserved + 1u),
                              error)) return false;
    }
    return true;
}

static bool chain_allocate(struct pfs3_volume *volume, uint32_t head,
                           uint32_t blocks, struct pfs3_chain *chain,
                           struct pfs3_error *error)
{
    uint32_t first = volume->root.last_reserved + 1u;
    uint32_t last = volume->root.disksize_blocks;
    uint32_t total = last > first ? last - first : 0u;
    uint32_t remaining = blocks;
    uint32_t scanned = 0u;
    uint32_t start_relative = total ? volume->root.roving % total : 0u;
    bool first_extent = true;
    struct bitmap_cache cache = {0};
    uint32_t available = volume->root.blocks_free > volume->root.always_free
                       ? volume->root.blocks_free - volume->root.always_free : 0u;

    chain_reset(chain);
    if (blocks > available) {
        werror(error, "not enough allocatable blocks above the always-free reserve");
        return false;
    }
    if (!blocks) return chain_push(chain, head, 0xffffffffu, 0u, error);
    if (!total) {
        werror(error, "volume has no data area");
        return false;
    }

    while (scanned < total && remaining) {
        uint32_t relative = (uint32_t)(((uint64_t)start_relative + scanned) % total);
        uint32_t block = first + relative;
        bool free_bit;
        uint32_t run_start;
        uint32_t run_count = 0u;
        uint32_t anode = head;

        if (!bitmap_get(volume, &cache, block, &free_bit, error)) goto fail;
        if (!free_bit) {
            scanned++;
            continue;
        }
        run_start = block;
        while (scanned < total && remaining) {
            uint32_t current_relative = (uint32_t)(((uint64_t)start_relative + scanned) % total);
            uint32_t current = first + current_relative;
            if (run_count && current != run_start + run_count) break; /* wrap */
            if (!bitmap_get(volume, &cache, current, &free_bit, error)) goto fail;
            if (!free_bit) break;
            run_count++;
            scanned++;
            remaining--;
        }
        if (!first_extent && !anode_alloc(volume, &anode, error)) goto fail;
        if (!chain_push(chain, anode, run_start, run_count, error)) {
            if (!first_extent) {
                struct pfs3_error ignored = {{0}};
                (void)anode_free(volume, anode, &ignored);
            }
            goto fail;
        }
        if (!bitmap_set_range(volume, run_start, run_count, false, error)) goto fail;
        cache.block_number = 0u;
        first_extent = false;
    }
    if (remaining) {
        werror(error, "not enough free blocks for fragmented allocation (%" PRIu32 " short)",
               remaining);
        goto fail;
    }
    return true;
fail:
    if (chain->count) {
        struct pfs3_error ignored = {{0}};
        (void)chain_release(volume, chain, false, false, &ignored);
    }
    chain_reset(chain);
    return false;
}

static bool chain_commit(struct pfs3_volume *volume,
                         const struct pfs3_chain *chain,
                         struct pfs3_error *error)
{
    size_t index;
    if (!chain->count) {
        werror(error, "cannot commit an empty extent chain");
        return false;
    }
    for (index = chain->count; index-- > 0u;) {
        struct pfs3_anode_value value;
        value.clustersize = chain->items[index].count;
        value.blocknr = chain->items[index].count
                      ? chain->items[index].start : 0xffffffffu;
        value.next = index + 1u < chain->count
                   ? chain->items[index + 1u].anode : 0u;
        if (!anode_set(volume, chain->items[index].anode, &value, error)) return false;
    }
    return true;
}

static bool chain_write(struct pfs3_volume *volume,
                        const struct pfs3_chain *chain,
                        const void *data, size_t size,
                        struct pfs3_error *error)
{
    const uint8_t *source = data;
    uint8_t *block = calloc(volume->fs_block_size, 1u);
    size_t done = 0u;
    size_t item;
    if (!block) {
        werror(error, "out of memory writing file data");
        return false;
    }
    for (item = 0u; item < chain->count && done < size; ++item) {
        uint32_t offset;
        for (offset = 0u; offset < chain->items[item].count && done < size; ++offset) {
            size_t take = size - done < volume->fs_block_size
                        ? size - done : volume->fs_block_size;
            memset(block, 0, volume->fs_block_size);
            memcpy(block, source + done, take);
            if (!fs_blocks_io(volume, chain->items[item].start + offset,
                              1u, block, true, error)) {
                free(block);
                return false;
            }
            done += take;
        }
    }
    free(block);
    if (done != size) {
        werror(error, "file data chain was shorter than requested size");
        return false;
    }
    return true;
}

static bool chain_read(struct pfs3_volume *volume,
                       const struct pfs3_chain *chain,
                       uint8_t *output, size_t size,
                       struct pfs3_error *error)
{
    uint8_t *block = malloc(volume->fs_block_size);
    size_t done = 0u;
    size_t item;
    if (!block) {
        werror(error, "out of memory reading file data");
        return false;
    }
    for (item = 0u; item < chain->count && done < size; ++item) {
        uint32_t offset;
        for (offset = 0u; offset < chain->items[item].count && done < size; ++offset) {
            size_t take = size - done < volume->fs_block_size
                        ? size - done : volume->fs_block_size;
            if (!fs_blocks_io(volume, chain->items[item].start + offset,
                              1u, block, false, error)) {
                free(block);
                return false;
            }
            memcpy(output + done, block, take);
            done += take;
        }
    }
    free(block);
    if (done != size) {
        werror(error, "file anode chain ended before file size");
        return false;
    }
    return true;
}

static void directory_reset(struct pfs3_directory *directory)
{
    free(directory->blocks);
    free(directory->records);
    memset(directory, 0, sizeof(*directory));
}

static bool directory_push_block(struct pfs3_directory *directory,
                                 uint32_t anode, uint32_t block,
                                 struct pfs3_error *error)
{
    if (directory->block_count == directory->block_capacity) {
        size_t next_capacity = directory->block_capacity
                             ? directory->block_capacity * 2u : 8u;
        struct pfs3_dir_block_ref *next;
        if (next_capacity < directory->block_capacity ||
            next_capacity > SIZE_MAX / sizeof(*next)) {
            werror(error, "directory block chain is too large");
            return false;
        }
        next = realloc(directory->blocks, next_capacity * sizeof(*next));
        if (!next) {
            werror(error, "out of memory growing directory block list");
            return false;
        }
        directory->blocks = next;
        directory->block_capacity = next_capacity;
    }
    directory->blocks[directory->block_count++] = (struct pfs3_dir_block_ref) {
        .anode = anode, .blocknr = block, .first_record = directory->count
    };
    return true;
}

static bool directory_push_record(struct pfs3_directory *directory,
                                  const struct pfs3_record *record,
                                  struct pfs3_error *error)
{
    if (directory->count == directory->capacity) {
        size_t next_capacity = directory->capacity ? directory->capacity * 2u : 32u;
        struct pfs3_record *next;
        if (next_capacity < directory->capacity ||
            next_capacity > SIZE_MAX / sizeof(*next)) {
            werror(error, "directory contains too many entries");
            return false;
        }
        next = realloc(directory->records, next_capacity * sizeof(*next));
        if (!next) {
            werror(error, "out of memory growing directory entry list");
            return false;
        }
        directory->records = next;
        directory->capacity = next_capacity;
    }
    directory->records[directory->count++] = *record;
    return true;
}

static size_t record_base_size(const struct pfs3_record *record)
{
    size_t name_length = strlen(record->name);
    size_t comment_length = strlen(record->comment);
    return (20u + name_length + comment_length) & ~(size_t)1u;
}

static size_t record_size(const struct pfs3_record *record)
{
    return record_base_size(record) + record->extra_len;
}

static bool record_mutation_supported(const struct pfs3_volume *volume,
                                      const struct pfs3_record *record,
                                      struct pfs3_error *error)
{
    if (!volume->dir_extension) return true;
    /* A link chain occupies the two lowest packed words. The host cannot
     * update its aliases when moving, resizing or deleting their target. */
    const uint16_t link_flags = 3u;
    if ((record->type != ST_FILE && record->type != ST_DIR) ||
        (record->extra_len >= 2u &&
         (rd16(record->extra + record->extra_len - 2u) & link_flags))) {
        werror(error, "unsupported mutation of linked or special object");
        return false;
    }
    return true;
}

static bool record_set_size(const struct pfs3_volume *volume,
                            struct pfs3_record *record, uint64_t size,
                            struct pfs3_error *error)
{
    if (size > pfs3_file_size_limit(volume)) {
        werror(error, "file size exceeds the PFS3 format limit");
        return false;
    }
    if (volume->large_file && size != record->size) {
        uint8_t *extra = record->extra;
        size_t length = record->extra_len;
        size_t offset;
        uint16_t high;
        uint16_t value = (uint16_t)(size >> 32);
        if (!length) {
            length = 2u;
            wr16(extra, 0u);
        }
        if (!pfs3_dir_size_high(extra, length, &offset, &high)) {
            werror(error, "malformed large-file directory extension");
            return false;
        }
        uint16_t flags = rd16(extra + length - 2u);
        if (value && !(flags & PFS3_DIR_SIZE_HIGH_FLAG)) {
            if (length > sizeof(record->extra) - 2u) {
                werror(error, "large-file directory extension is too large");
                return false;
            }
            memmove(extra + offset + 2u, extra + offset, length - offset);
            length += 2u;
            flags |= PFS3_DIR_SIZE_HIGH_FLAG;
        } else if (!value && (flags & PFS3_DIR_SIZE_HIGH_FLAG)) {
            memmove(extra + offset, extra + offset + 2u, length - offset - 2u);
            length -= 2u;
            flags &= (uint16_t)~PFS3_DIR_SIZE_HIGH_FLAG;
        }
        if (value) wr16(extra + offset, value);
        wr16(extra + length - 2u, flags);
        record->extra_len = length;
    }
    record->size = size;
    return true;
}

static bool parse_record(struct pfs3_volume *volume, const uint8_t *block,
                         size_t position, struct pfs3_record *record,
                         size_t *next_position, struct pfs3_error *error)
{
    uint8_t next;
    bool indexed = pfs3_directory_indexing(volume);
    size_t name_length;
    size_t comment_offset;
    size_t comment_length = 0u;
    size_t base;
    if (position >= volume->reserved_block_size || !(next = block[position])) {
        werror(error, "directory entry is absent");
        return false;
    }
    if (next < 20u || position + next > volume->reserved_block_size ||
        (indexed && ((next & 1u) || position + next == volume->reserved_block_size))) {
        werror(error, "invalid directory entry size %u", (unsigned)next);
        return false;
    }
    name_length = block[position + 17u];
    if (name_length > PFS3_MAX_NAME || 18u + name_length > next ||
        (indexed && (!name_length || 18u + name_length == next ||
                     memchr(block + position + 18u, 0, name_length)))) {
        werror(error, "invalid directory entry name length");
        return false;
    }
    comment_offset = position + 18u + name_length;
    if (comment_offset < position + next) {
        comment_length = block[comment_offset];
        if (comment_length > sizeof(record->comment) - 1u ||
            comment_offset + 1u + comment_length > position + next ||
            (indexed && memchr(block + comment_offset + 1u, 0, comment_length))) {
            werror(error, "invalid directory entry comment length");
            return false;
        }
    }
    memset(record, 0, sizeof(*record));
    record->type = (int8_t)block[position + 1u];
    record->anode = rd32(block + position + 2u);
    record->size = rd32(block + position + 6u);
    record->day = rd16(block + position + 10u);
    record->minute = rd16(block + position + 12u);
    record->tick = rd16(block + position + 14u);
    record->protection = block[position + 16u];
    memcpy(record->name, block + position + 18u, name_length);
    record->name[name_length] = '\0';
    if (comment_length) {
        memcpy(record->comment, block + comment_offset + 1u, comment_length);
    }
    record->comment[comment_length] = '\0';
    base = record_base_size(record);
    if (base > next) {
        werror(error, "directory entry base exceeds record size");
        return false;
    }
    record->extra_len = next - base;
    if (record->extra_len > sizeof(record->extra)) {
        werror(error, "directory extension is too large");
        return false;
    }
    if (record->extra_len) {
        memcpy(record->extra, block + position + base, record->extra_len);
    }
    if (volume->large_file) {
        size_t offset;
        uint16_t high;
        if (!pfs3_dir_size_high(record->extra, record->extra_len, &offset, &high)) {
            werror(error, "malformed large-file directory extension");
            return false;
        }
        record->size |= (uint64_t)high << 32;
    }
    *next_position = position + next;
    return true;
}

static int compare_block_anodes(const void *left, const void *right)
{
    uint32_t a = ((const struct pfs3_dir_block_ref *)left)->anode;
    uint32_t b = ((const struct pfs3_dir_block_ref *)right)->anode;
    return (a > b) - (a < b);
}

static struct pfs3_dir_block_ref *indexed_block(struct pfs3_directory *directory,
                                                uint32_t anode)
{
    struct pfs3_dir_block_ref key = {.anode = anode};
    return bsearch(&key, directory->blocks, directory->block_count,
                   sizeof(key), compare_block_anodes);
}

static bool validate_index_node(struct pfs3_volume *volume,
                                struct pfs3_directory *directory,
                                struct pfs3_dir_block_ref *node, uint16_t tag,
                                uint32_t epoch, uint32_t low, uint64_t high,
                                struct pfs3_error *error)
{
    uint8_t block[4096];
    const uint8_t *items = block + PFS3_DIR_HEADER_SIZE + PFS3_IX_NODE_HEADER_SIZE;
    uint16_t count;

    if (!node || node->indexed || node->tag != tag ||
        node->datestamp < epoch || node->datestamp > volume->root.datestamp) return false;
    node->indexed = true;
    if (!reserved_io(volume, node->blocknr, block, false, error)) return false;
    count = rd16(block + PFS3_DIR_HEADER_SIZE + 2u);
    if (!count && (tag == PFS3_IX_TAG_ROOT || low || high != (UINT64_C(1) << 32))) return false;
    for (size_t i = 0; i < count; ++i) {
        const uint8_t *item = items + i * PFS3_IX_ITEM_SIZE;
        uint32_t key = rd32(item);
        uint32_t item_low = i ? key : low;
        uint64_t item_high = i + 1u < count ? rd32(item + PFS3_IX_ITEM_SIZE) : high;
        struct pfs3_dir_block_ref *child = indexed_block(directory, rd32(item + 4u));
        /* First items inherit the lower bound even when their stored key is
         * larger, for example after the first leaf or root item was deleted. */
        if (key < item_low || (i && item_low <= low) ||
            item_low >= item_high || item_high > high || !child) return false;
        if (tag == PFS3_IX_TAG_ROOT) {
            if (!validate_index_node(volume, directory, child, PFS3_IX_TAG_INDEX,
                                     epoch, item_low, item_high, error)) return false;
        } else {
            uint32_t previous = item_low;
            if (child->tag != PFS3_IX_TAG_LEAF || child->indexed) return false;
            child->indexed = true;
            for (size_t j = 0; j < child->record_count; ++j) {
                const char *name = directory->records[child->first_record + j].name;
                uint32_t hash = pfs3_index_name_hash((const uint8_t *)name, strlen(name));
                if (hash < previous || hash >= item_high) return false;
                previous = hash;
            }
        }
    }
    return true;
}

static bool validate_directory_index(struct pfs3_volume *volume,
                                     const struct pfs3_directory *directory,
                                     uint32_t anchor, struct pfs3_error *error)
{
    struct pfs3_directory sorted = *directory;
    struct pfs3_dir_block_ref *node;
    uint8_t extension[4096];
    uint32_t epoch;
    bool ok = true;

    /* A zero anchor is a native unindexed or unfinished shadow directory.
     * A pre-epoch anchor is also inactive. In both cases all entries come
     * from the already validated chain, regardless of leftover index links. */
    if (!anchor) return true;
    if (!reserved_io(volume, volume->root.extension_block, extension, false, error)) return false;
    if (rd16(extension) != ID_EXT) {
        werror(error, "invalid indexed directory root extension");
        return false;
    }
    epoch = rd32(extension + EXT_INDEX_EPOCH_OFFSET);
    sorted.blocks = malloc(sorted.block_count * sizeof(*sorted.blocks));
    if (!sorted.blocks) {
        werror(error, "out of memory validating directory index");
        return false;
    }
    memcpy(sorted.blocks, directory->blocks, sorted.block_count * sizeof(*sorted.blocks));
    qsort(sorted.blocks, sorted.block_count, sizeof(*sorted.blocks), compare_block_anodes);
    node = indexed_block(&sorted, anchor);
    if (!node || node->tag < PFS3_IX_TAG_ROOT) {
        ok = false;
    } else if (node->datestamp >= epoch) {
        ok = validate_index_node(volume, &sorted, node, node->tag, epoch, 0u,
                                 UINT64_C(1) << 32, error);
        for (size_t i = 0; ok && i < sorted.block_count; ++i) {
            const struct pfs3_dir_block_ref *ref = &sorted.blocks[i];
            if (ref->anode != sorted.anode && (ref->tag || ref->record_count) && !ref->indexed) {
                ok = false;
            }
        }
    }
    free(sorted.blocks);
    if (!ok && (!error || !error->message[0])) {
        werror(error, "invalid anchored index for directory anode %" PRIu32, directory->anode);
    }
    return ok;
}

static int compare_indexed_names(const void *left, const void *right)
{
    const struct pfs3_record *const *a = left;
    const struct pfs3_record *const *b = right;
    return pfs3_index_name_compare((*a)->name, (*b)->name);
}

static bool validate_indexed_names(const struct pfs3_directory *directory,
                                   struct pfs3_error *error)
{
    const struct pfs3_record **names;
    if (directory->count < 2u) return true;
    names = malloc(directory->count * sizeof(*names));
    if (!names) {
        werror(error, "out of memory checking indexed directory names");
        return false;
    }
    for (size_t i = 0; i < directory->count; ++i) names[i] = &directory->records[i];
    qsort(names, directory->count, sizeof(*names), compare_indexed_names);
    for (size_t i = 1; i < directory->count; ++i) {
        if (!pfs3_index_name_compare(names[i - 1u]->name, names[i]->name)) {
            werror(error, "duplicate indexed directory name '%s'", names[i]->name);
            free(names);
            return false;
        }
    }
    free(names);
    return true;
}

static bool directory_load(struct pfs3_volume *volume, uint32_t anode_number,
                           struct pfs3_directory *directory, bool validate_index,
                           struct pfs3_error *error)
{
    uint32_t current = anode_number;
    uint32_t steps = 0u;
    uint32_t anchor = 0u;
    struct u32set seen_anodes = {0}, seen_blocks = {0};
    uint8_t *block = malloc(volume->reserved_block_size);
    directory_reset(directory);
    directory->anode = anode_number;
    directory->indexing = pfs3_directory_indexing(volume);
    if (!block) {
        werror(error, "out of memory loading directory");
        return false;
    }
    while (current) {
        struct pfs3_anode_value value;
        uint32_t offset;
        if (++steps > MAX_CHAIN_STEPS) {
            werror(error, "directory anode chain is too long or cyclic");
            goto fail;
        }
        if (!anode_get(volume, current, &value, error)) goto fail;
        if (!value.clustersize || value.blocknr == 0xffffffffu) {
            werror(error, "directory anode %" PRIu32 " is uninitialised", current);
            goto fail;
        }
        if (directory->indexing) {
            bool already;
            if (value.clustersize != 1u) {
                werror(error, "unsupported multi-block indexed directory anode %" PRIu32, current);
                goto fail;
            }
            if (!u32set_add(&seen_anodes, current, &already, error)) goto fail;
            if (!already && !u32set_add(&seen_blocks, value.blocknr, &already, error)) goto fail;
            if (already) {
                werror(error, "duplicate anode or block in indexed directory %" PRIu32, anode_number);
                goto fail;
            }
            if (validate_index) {
                bool free_bit;
                uint32_t block_number = value.blocknr;
                if (block_number < volume->root.first_reserved ||
                    (uint64_t)block_number + volume->reserved_cluster >
                     (uint64_t)volume->root.last_reserved + 1u ||
                    (block_number - volume->root.first_reserved) % volume->reserved_cluster) {
                    werror(error, "indexed directory block is outside the reserved area");
                    goto fail;
                }
                if (!reserved_bitmap_bit(volume,
                                         (block_number - volume->root.first_reserved) / volume->reserved_cluster,
                                         &free_bit, error)) goto fail;
                if (free_bit) {
                    werror(error, "indexed directory block %" PRIu32 " is marked free", block_number);
                    goto fail;
                }
            }
        }
        for (offset = 0u; offset < value.clustersize; ++offset) {
            uint32_t block_number = value.blocknr + offset;
            size_t position = PFS3_DIR_HEADER_SIZE;
            bool head = !directory->block_count;
            uint16_t tag = 0u;
            struct pfs3_dir_block_ref *ref;
            if (!reserved_io(volume, block_number, block, false, error) ||
                rd16(block) != ID_DBLK) {
                if (!error->message[0]) werror(error, "invalid directory block");
                goto fail;
            }
            if (head) {
                directory->parent = rd32(block + 16u);
                anchor = rd32(block + 8u);
            }
            if (directory->indexing &&
                (!pfs3_indexed_dir_block(volume, anode_number, block_number,
                                          head, block, &tag, error) ||
                 directory->parent != rd32(block + 16u))) {
                if (!error->message[0]) werror(error, "inconsistent indexed directory parent");
                goto fail;
            }
            if (!directory_push_block(directory, current, block_number, error)) goto fail;
            ref = &directory->blocks[directory->block_count - 1u];
            ref->tag = tag;
            ref->datestamp = rd32(block + 4u);
            if (tag >= PFS3_IX_TAG_ROOT) continue;
            while (position < volume->reserved_block_size && block[position]) {
                struct pfs3_record record;
                size_t next_position;
                if (!parse_record(volume, block, position, &record,
                                  &next_position, error) ||
                    !directory_push_record(directory, &record, error)) goto fail;
                position = next_position;
            }
            ref->record_count = directory->count - ref->first_record;
        }
        if (value.next == current) {
            werror(error, "self-referencing directory anode");
            goto fail;
        }
        current = value.next;
    }
    if (!directory->block_count) {
        werror(error, "directory has no blocks");
        goto fail;
    }
    if (directory->indexing && validate_index &&
        (!validate_directory_index(volume, directory, anchor, error) ||
         !validate_indexed_names(directory, error))) goto fail;
    free(block);
    u32set_reset(&seen_anodes);
    u32set_reset(&seen_blocks);
    return true;
fail:
    free(block);
    u32set_reset(&seen_anodes);
    u32set_reset(&seen_blocks);
    directory_reset(directory);
    return false;
}

static size_t directory_blocks_needed(const struct pfs3_volume *volume,
                                      const struct pfs3_directory *directory)
{
    size_t blocks = 1u;
    size_t used = 20u;
    size_t index;
    for (index = 0u; index < directory->count; ++index) {
        size_t size = record_size(&directory->records[index]);
        if (used + size + 1u > volume->reserved_block_size) {
            blocks++;
            used = 20u;
        }
        used += size;
    }
    return blocks;
}

static bool encode_record(const struct pfs3_volume *volume,
                          const struct pfs3_record *record, uint8_t *output,
                          size_t capacity, size_t *written,
                          struct pfs3_error *error)
{
    size_t name_length = strlen(record->name);
    size_t comment_length = strlen(record->comment);
    size_t size = record_size(record);
    size_t base = record_base_size(record);
    if (size > 255u || size > capacity || name_length > PFS3_MAX_NAME ||
        comment_length > 255u || record->size > pfs3_file_size_limit(volume)) {
        werror(error, "directory entry is too large or unsupported");
        return false;
    }
    memset(output, 0, size);
    output[0] = (uint8_t)size;
    output[1] = (uint8_t)record->type;
    wr32(output + 2u, record->anode);
    wr32(output + 6u, (uint32_t)record->size);
    wr16(output + 10u, record->day);
    wr16(output + 12u, record->minute);
    wr16(output + 14u, record->tick);
    output[16u] = record->protection;
    output[17u] = (uint8_t)name_length;
    memcpy(output + 18u, record->name, name_length);
    output[18u + name_length] = (uint8_t)comment_length;
    if (comment_length) {
        memcpy(output + 19u + name_length, record->comment, comment_length);
    }
    if (record->extra_len) memcpy(output + base, record->extra, record->extra_len);
    *written = size;
    return true;
}

static bool directory_save(struct pfs3_volume *volume,
                           struct pfs3_directory *directory,
                           struct pfs3_error *error)
{
    size_t needed = directory_blocks_needed(volume, directory);
    uint8_t *block = NULL;
    size_t record_index = 0u;
    size_t block_index;

    while (directory->block_count < needed) {
        uint32_t new_anode = 0u;
        uint32_t new_block = 0u;
        struct pfs3_anode_value tail;
        struct pfs3_anode_value fresh = {1u, 0u, 0u};
        struct pfs3_error ignored = {{0}};
        size_t tail_index = directory->block_count - 1u;
        uint32_t tail_anode = directory->blocks[tail_index].anode;
        if (!anode_alloc(volume, &new_anode, error)) return false;
        if (!reserved_alloc(volume, &new_block, error)) {
            (void)anode_free(volume, new_anode, &ignored);
            return false;
        }
        fresh.blocknr = new_block;
        if (!anode_set(volume, new_anode, &fresh, error) ||
            !anode_get(volume, tail_anode, &tail, error)) {
            (void)reserved_set_free(volume, new_block, true, &ignored);
            (void)anode_free(volume, new_anode, &ignored);
            return false;
        }
        if (tail.next != 0u) {
            werror(error, "directory tail changed during extension");
            return false;
        }
        tail.next = new_anode;
        if (!anode_set(volume, tail_anode, &tail, error) ||
            !directory_push_block(directory, new_anode, new_block, error)) return false;
    }

    while (directory->block_count > needed) {
        size_t last_index = directory->block_count - 1u;
        size_t previous_index = last_index - 1u;
        uint32_t last_anode = directory->blocks[last_index].anode;
        uint32_t previous_anode = directory->blocks[previous_index].anode;
        struct pfs3_anode_value previous;
        struct pfs3_anode_value gone;
        if (!anode_get(volume, previous_anode, &previous, error) ||
            !anode_get(volume, last_anode, &gone, error)) return false;
        if (gone.clustersize != 1u || gone.blocknr != directory->blocks[last_index].blocknr) {
            werror(error, "unsupported multi-block directory extent during prune");
            return false;
        }
        previous.next = gone.next;
        if (!anode_set(volume, previous_anode, &previous, error) ||
            !reserved_set_free(volume, gone.blocknr, true, error) ||
            !anode_free(volume, last_anode, error)) return false;
        directory->block_count--;
    }

    block = malloc(volume->reserved_block_size);
    if (!block) {
        werror(error, "out of memory saving directory");
        return false;
    }
    for (block_index = 0u; block_index < needed; ++block_index) {
        size_t position = 20u;
        memset(block, 0, volume->reserved_block_size);
        wr16(block, ID_DBLK);
        uint32_t stamp = volume->root.datestamp;
        if (!pfs3_directory_indexing(volume)) stamp++;
        wr32(block + 4u, stamp);
        /* Repacking has the on-disk effect of IxDropIndex: the head has
         * anchor zero, every retained block has tag zero, and the pruned
         * tail has been returned to the reserved allocator. The journal
         * covers all directory blocks, anodes, and allocation changes. */
        if (pfs3_directory_indexing(volume) && block_index) {
            wr32(block + 8u, directory->blocks[block_index].anode);
        }
        wr32(block + 12u, directory->anode);
        wr32(block + 16u, directory->parent);
        while (record_index < directory->count) {
            size_t written;
            size_t size = record_size(&directory->records[record_index]);
            if (position + size + 1u > volume->reserved_block_size) break;
            if (!encode_record(volume, &directory->records[record_index],
                               block + position,
                               volume->reserved_block_size - position,
                               &written, error)) {
                free(block);
                return false;
            }
            position += written;
            record_index++;
        }
        block[position] = 0u;
        if (!reserved_io(volume, directory->blocks[block_index].blocknr,
                         block, true, error)) {
            free(block);
            return false;
        }
    }
    free(block);
    if (record_index != directory->count) {
        werror(error, "directory records did not fit allocated blocks");
        return false;
    }
    return true;
}

static int directory_find(const struct pfs3_directory *directory,
                          const char *name)
{
    size_t index;
    for (index = 0u; index < directory->count; ++index) {
        const char *existing = directory->records[index].name;
        if ((directory->indexing ? pfs3_index_name_compare(existing, name)
                                 : strcasecmp(existing, name)) == 0) return (int)index;
    }
    return -1;
}

static bool directory_record_fits(const struct pfs3_volume *volume,
                                  const struct pfs3_record *record,
                                  struct pfs3_error *error)
{
    size_t size = record_size(record);
    if (size > 255u || size + 21u > volume->reserved_block_size) {
        werror(error, "directory entry is too large");
        return false;
    }
    return true;
}

static bool split_parent(const struct pfs3_volume *volume, const char *path, char parent[PFS3_MAX_PATH],
                         char name[PFS3_MAX_NAME + 1u],
                         struct pfs3_error *error)
{
    char copy[PFS3_MAX_PATH];
    char *start;
    char *slash;
    size_t length;
    size_t parent_length;
    size_t name_length;
    if (!path || strlen(path) >= sizeof(copy)) {
        werror(error, "invalid or too-long path");
        return false;
    }
    memcpy(copy, path, strlen(path) + 1u);
    start = pfs3_object_start(volume, copy, error);
    if (!start) return false;
    while (*start == '/') start++;
    length = strlen(start);
    while (length && start[length - 1u] == '/') start[--length] = '\0';
    if (!*start) {
        werror(error, "root cannot be used as an object path");
        return false;
    }
    slash = strrchr(start, '/');
    if (slash) {
        parent_length = (size_t)(slash - start);
        name_length = strlen(slash + 1u);
        if (parent_length + 2u > PFS3_MAX_PATH ||
            !name_length || name_length > PFS3_MAX_NAME) {
            werror(error, "invalid PFS3 object path");
            return false;
        }
        parent[0] = '/';
        memcpy(parent + 1u, start, parent_length);
        parent[parent_length + 1u] = '\0';
        memcpy(name, slash + 1u, name_length + 1u);
    } else {
        name_length = strlen(start);
        if (!name_length || name_length > PFS3_MAX_NAME) {
            werror(error, "invalid PFS3 object name");
            return false;
        }
        memcpy(parent, "/", 2u);
        memcpy(name, start, name_length + 1u);
    }
    if (!strcmp(name, ".") || !strcmp(name, "..") ||
        strchr(name, ':') || strchr(name, '/')) {
        werror(error, "invalid PFS3 object name");
        return false;
    }
    return true;
}

static bool resolve_directory_anode(struct pfs3_volume *volume,
                                    const char *path, uint32_t *anode,
                                    struct pfs3_error *error)
{
    struct pfs3_dir_entry entry;
    bool root;
    if (!pfs3_lookup_path(volume, path, &entry, &root, error)) return false;
    if (!root && !pfs3_type_is_directory(entry.type)) {
        werror(error, "'%s' is not a directory", path);
        return false;
    }
    *anode = root ? PFS3_ANODE_ROOTDIR : entry.anode;
    return true;
}

static bool locate_record(struct pfs3_volume *volume, const char *path,
                          struct pfs3_directory *parent_directory,
                          int *index, char base[PFS3_MAX_NAME + 1u],
                          bool validate_index, struct pfs3_error *error)
{
    char parent[PFS3_MAX_PATH];
    uint32_t parent_anode;
    if (!split_parent(volume, path, parent, base, error) ||
        !resolve_directory_anode(volume, parent, &parent_anode, error) ||
        !directory_load(volume, parent_anode, parent_directory, validate_index, error)) return false;
    *index = directory_find(parent_directory, base);
    if (*index < 0) {
        werror(error, "'%s' was not found", path);
        directory_reset(parent_directory);
        return false;
    }
    return true;
}

static void initialise_record(struct pfs3_volume *volume,
                              struct pfs3_record *record,
                              int8_t type, uint32_t anode,
                              const char *name)
{
    memset(record, 0, sizeof(*record));
    record->type = type;
    record->anode = anode;
    amiga_now(&record->day, &record->minute, &record->tick);
    snprintf(record->name, sizeof(record->name), "%s", name);
    if (volume->dir_extension) {
        record->extra_len = 2u;
        record->extra[0] = 0u;
        record->extra[1] = 0u;
    }
}

static bool read_record_data(struct pfs3_volume *volume,
                             const struct pfs3_record *record,
                             uint8_t **data, size_t *size,
                             struct pfs3_error *error)
{
    struct pfs3_chain chain = {0};
    uint8_t *output;
    if (!pfs3_type_is_file(record->type) || record->size > SIZE_MAX) {
        werror(error, "object is not a readable regular file");
        return false;
    }
    output = malloc(record->size ? (size_t)record->size : 1u);
    if (!output) {
        werror(error, "out of memory reading file");
        return false;
    }
    if (!chain_load(volume, record->anode, &chain, error) ||
        chain.total_blocks < (record->size + volume->fs_block_size - 1u) /
                             volume->fs_block_size ||
        !chain_read(volume, &chain, output, (size_t)record->size, error)) {
        chain_reset(&chain);
        free(output);
        return false;
    }
    chain_reset(&chain);
    *data = output;
    *size = (size_t)record->size;
    return true;
}

static bool replace_file_data(struct pfs3_volume *volume,
                              struct pfs3_directory *directory,
                              int index, const void *data, size_t size,
                              struct pfs3_error *error)
{
    struct pfs3_record *record = &directory->records[index];
    struct pfs3_chain old_chain = {0};
    struct pfs3_chain new_chain = {0};
    uint32_t blocks;
    bool committed = false;
    if (!file_block_count(volume, size, &blocks, error) ||
        !record_set_size(volume, record, size, error) ||
        !directory_record_fits(volume, record, error) ||
        !chain_load(volume, record->anode, &old_chain, error) ||
        !chain_allocate(volume, record->anode, blocks, &new_chain, error) ||
        !chain_write(volume, &new_chain, data, size, error) ||
        !chain_commit(volume, &new_chain, error)) goto fail;
    committed = true;
    if (blocks && !root_update_free(volume, -(int64_t)blocks,
                                    new_chain.items[0].start -
                                    (volume->root.last_reserved + 1u), error)) goto fail;
    amiga_now(&record->day, &record->minute, &record->tick);
    if (!directory_save(volume, directory, error)) goto fail;
    if (!chain_release(volume, &old_chain, false, true, error)) goto fail;
    chain_reset(&old_chain);
    chain_reset(&new_chain);
    return true;
fail:
    {
        struct pfs3_error ignored = {{0}};
        if (committed) (void)chain_commit(volume, &old_chain, &ignored);
        (void)chain_release(volume, &new_chain, false, committed && blocks != 0u, &ignored);
    }
    chain_reset(&old_chain);
    chain_reset(&new_chain);
    return false;
}

bool pfs3_read_file(struct pfs3_volume *volume, const char *path,
                    uint8_t **data, size_t *size,
                    struct pfs3_error *error)
{
    struct pfs3_directory directory = {0};
    char name[PFS3_MAX_NAME + 1u];
    int index;
    bool ok;
    if (!locate_record(volume, path, &directory, &index, name, false, error)) return false;
    ok = read_record_data(volume, &directory.records[index], data, size, error);
    directory_reset(&directory);
    return ok;
}

static bool pfs3_write_file_impl(struct pfs3_volume *volume, const char *path,
                     const void *data, size_t size, bool overwrite,
                     struct pfs3_error *error)
{
    struct pfs3_directory directory = {0};
    struct pfs3_record record;
    struct pfs3_chain chain = {0};
    char parent[PFS3_MAX_PATH];
    char name[PFS3_MAX_NAME + 1u];
    uint32_t parent_anode;
    uint32_t anode = 0u;
    uint32_t blocks;
    int index;
    bool committed = false;
    struct pfs3_error ignored = {{0}};

    if (!require_writable(volume, error) || !file_block_count(volume, size, &blocks, error) ||
        (!data && size != 0u)) {
        if (!error->message[0]) werror(error, "unsupported file write request");
        return false;
    }
    if (!split_parent(volume, path, parent, name, error) ||
        !resolve_directory_anode(volume, parent, &parent_anode, error) ||
        !directory_load(volume, parent_anode, &directory, true, error)) return false;
    index = directory_find(&directory, name);
    if (index >= 0) {
        if (!overwrite) {
            werror(error, "'%s' already exists", path);
            directory_reset(&directory);
            return false;
        }
        if (!pfs3_type_is_file(directory.records[index].type)) {
            werror(error, "'%s' is not a regular file", path);
            directory_reset(&directory);
            return false;
        }
        if (!record_mutation_supported(volume, &directory.records[index], error)) {
            directory_reset(&directory);
            return false;
        }
        {
            bool ok = replace_file_data(volume, &directory, index, data, size, error);
            directory_reset(&directory);
            return ok;
        }
    }

    if (!anode_alloc(volume, &anode, error)) goto fail;
    initialise_record(volume, &record, ST_FILE, anode, name);
    if (!record_set_size(volume, &record, size, error) ||
        !directory_record_fits(volume, &record, error)) goto fail;
    if (!chain_allocate(volume, anode, blocks, &chain, error) ||
        !chain_write(volume, &chain, data, size, error) ||
        !chain_commit(volume, &chain, error)) goto fail;
    committed = true;
    if (blocks && !root_update_free(volume, -(int64_t)blocks,
                                    chain.items[0].start -
                                    (volume->root.last_reserved + 1u), error)) goto fail;
    if (!directory_push_record(&directory, &record, error) ||
        !directory_save(volume, &directory, error)) goto fail;
    chain_reset(&chain);
    directory_reset(&directory);
    return true;
fail:
    if (chain.count) {
        (void)chain_release(volume, &chain, true, committed && chain.total_blocks != 0u,
                            &ignored);
    } else if (anode) {
        (void)anode_free(volume, anode, &ignored);
    }
    chain_reset(&chain);
    directory_reset(&directory);
    return false;
}

/* Byte ranges on regular files. The caller serialises access to the volume.
 * All metadata and data mutations share the existing undo transaction. */
static bool range_io(struct pfs3_volume *v, const struct pfs3_chain *c,
                     uint64_t off, void *buf, size_t len, bool write,
                     struct pfs3_error *err)
{
    uint64_t bs = v->fs_block_size;
    for (size_t i = 0; i < c->count && len; ++i) {
        uint64_t bytes = c->items[i].count * bs;
        if (off >= bytes) { off -= bytes; continue; }
        size_t n = bytes - off < len ? (size_t)(bytes - off) : len;
        if (!volume_io(v, c->items[i].start * bs + off, buf, n, write, err)) return false;
        buf = (uint8_t *)buf + n;
        len -= n;
        off = 0;
    }
    if (len) werror(err, "short range in file chain");
    return !len;
}

static bool valid_chain(struct pfs3_volume *v, struct pfs3_record *r,
                        struct pfs3_chain *c, struct pfs3_error *err)
{
    uint32_t blocks;
    if (r->type != ST_FILE || !file_block_count(v, r->size, &blocks, err) ||
        !chain_load(v, r->anode, c, err) ||
        c->total_blocks != blocks) {
        werror(err, "unsupported file or inconsistent allocation length");
        return false;
    }
    return true;
}

bool pfs3_read_range(struct pfs3_volume *v, const char *path, uint64_t off,
                     void *buf, size_t len, struct pfs3_error *err)
{
    struct pfs3_error local = {{0}};
    struct pfs3_directory d = {0};
    struct pfs3_chain c = {0};
    char name[PFS3_MAX_NAME+1];
    int idx;
    if (!err) err = &local;
    err->message[0] = 0;
    if (!locate_record(v,path,&d,&idx,name,false,err)) return false;
    struct pfs3_record *r = &d.records[idx];
    bool ok = (!len || buf) && off <= r->size && len <= r->size-off &&
              valid_chain(v,r,&c,err) && range_io(v,&c,off,buf,len,false,err);
    if (!ok && !err->message[0]) werror(err,"invalid read range");
    chain_reset(&c);
    directory_reset(&d);
    return ok;
}

static bool resize_chain(struct pfs3_volume *v, struct pfs3_chain *c,
                         uint32_t wanted, struct pfs3_error *err)
{
    uint32_t old = c->total_blocks, first = v->root.last_reserved + 1u;
    uint32_t cursor = v->root.roving;
    if (wanted == old) return true;
    if (wanted > old) {
        struct pfs3_chain tail = {0};
        struct pfs3_extent *last = &c->items[c->count-1];
        if (old) v->root.roving = last->start + last->count - first;
        if (!chain_allocate(v,c->items[0].anode,wanted-old,&tail,err)) return false;
        bool ok = true;
        for (size_t i=0; i<tail.count; ++i) {
            struct pfs3_extent e = tail.items[i];
            cursor = e.start + e.count - first;
            if (!i && !old) {
                c->items[0] = e;
                c->total_blocks = e.count;
            } else if (!i && last->start + last->count == e.start) {
                last->count += e.count;
                c->total_blocks += e.count;
            } else {
                if ((!i && !anode_alloc(v,&e.anode,err)) ||
                    !chain_push(c,e.anode,e.start,e.count,err)) { ok=false; break; }
            }
        }
        chain_reset(&tail);
        if (!ok) return false;
    } else {
        uint32_t left = wanted;
        size_t keep = 1;
        for (size_t i=0; i<c->count; ++i) {
            struct pfs3_extent *e = &c->items[i];
            uint32_t take = left < e->count ? left : e->count;
            if (!bitmap_set_range(v, e->start + take, e->count - take, true, err))
                return false;
            if (take) keep=i+1;
            else if (i && !anode_free(v,e->anode,err)) return false;
            left -= take;
            e->count = take;
        }
        c->count = keep;
        c->total_blocks = wanted;
    }
    return chain_commit(v,c,err) && root_update_free(v,(int64_t)old-wanted,cursor,err);
}

static bool edit_range(struct pfs3_volume *v, const char *path, uint64_t off,
                       const void *data, size_t len, bool resize, bool append,
                       struct pfs3_error *err)
{
    struct pfs3_directory d = {0};
    struct pfs3_chain c = {0};
    char name[PFS3_MAX_NAME+1];
    int idx;
    bool ok = false;
    if (!require_writable(v,err) || !locate_record(v,path,&d,&idx,name,true,err)) return false;
    struct pfs3_record *r = &d.records[idx];
    uint64_t old_size = r->size;
    uint64_t limit = pfs3_file_size_limit(v);
    uint32_t blocks;
    if (append) off = r->size;
    if (off > limit || len > limit - off || (len && !data)) {
        werror(err,"invalid write range or file size exceeds the PFS3 format limit"); goto out;
    }
    if (!record_mutation_supported(v, r, err) || !valid_chain(v,r,&c,err)) goto out;
    if (!resize && !len) { ok=true; goto out; }
    uint64_t size = resize ? off : (off+len > r->size ? off+len : r->size);
    if (!file_block_count(v, size, &blocks, err) ||
        !record_set_size(v, r, size, err) || !directory_record_fits(v, r, err) ||
        !resize_chain(v, &c, blocks, err)) goto out;
    /* A gap, including bytes previously truncated, must read back as zero. */
    static const uint8_t zero[16384] = {0};
    uint8_t previous[sizeof zero];
    for (uint64_t pos = old_size; pos < off;) {
        size_t n = off-pos > sizeof zero ? sizeof zero : (size_t)(off-pos);
        if (!range_io(v, &c, pos, previous, n, false, err)) goto out;
        if (memcmp(previous, zero, n) && !range_io(v, &c, pos, (void *)zero, n, true, err)) goto out;
        pos += n;
    }
    if (len && !range_io(v,&c,off,(void *)data,len,true,err)) goto out;
    amiga_now(&r->day,&r->minute,&r->tick);
    ok = directory_save(v,&d,err);
out:
    chain_reset(&c);
    directory_reset(&d);
    return ok;
}

bool pfs3_write_range(struct pfs3_volume *v, const char *path, uint64_t off,
                      const void *data, size_t len, struct pfs3_error *err)
{
    struct pfs3_error local = {{0}};
    if (!err) err=&local;
    err->message[0]=0;
    if (!pfs3_transaction_begin(v,err)) return false;
    bool ok = edit_range(v,path,off,data,len,false,false,err);
    return pfs3_transaction_end(v,ok,err);
}
static bool pfs3_make_directory_impl(struct pfs3_volume *volume, const char *path,
                         struct pfs3_error *error)
{
    char parent[PFS3_MAX_PATH];
    char name[PFS3_MAX_NAME + 1u];
    uint32_t parent_anode;
    uint32_t anode = 0u;
    uint32_t block_number = 0u;
    struct pfs3_directory parent_directory = {0};
    struct pfs3_directory new_directory = {0};
    struct pfs3_record record;
    struct pfs3_anode_value value = {1u, 0u, 0u};
    struct pfs3_error ignored = {{0}};

    if (!require_writable(volume, error) ||
        !split_parent(volume, path, parent, name, error) ||
        !resolve_directory_anode(volume, parent, &parent_anode, error) ||
        !directory_load(volume, parent_anode, &parent_directory, true, error)) return false;
    if (directory_find(&parent_directory, name) >= 0) {
        werror(error, "'%s' already exists", path);
        directory_reset(&parent_directory);
        return false;
    }
    if (!anode_alloc(volume, &anode, error) ||
        !reserved_alloc(volume, &block_number, error)) goto fail;
    value.blocknr = block_number;
    if (!anode_set(volume, anode, &value, error)) goto fail;
    new_directory.anode = anode;
    new_directory.parent = parent_anode;
    if (!directory_push_block(&new_directory, anode, block_number, error) ||
        !directory_save(volume, &new_directory, error)) goto fail;
    initialise_record(volume, &record, ST_DIR, anode, name);
    if (!directory_record_fits(volume, &record, error) ||
        !directory_push_record(&parent_directory, &record, error) ||
        !directory_save(volume, &parent_directory, error)) goto fail;
    directory_reset(&new_directory);
    directory_reset(&parent_directory);
    return true;
fail:
    if (block_number) (void)reserved_set_free(volume, block_number, true, &ignored);
    if (anode) (void)anode_free(volume, anode, &ignored);
    directory_reset(&new_directory);
    directory_reset(&parent_directory);
    return false;
}

static bool free_directory_chain(struct pfs3_volume *volume, uint32_t head,
                                 struct pfs3_error *error)
{
    uint32_t current = head;
    uint32_t steps = 0u;
    while (current) {
        struct pfs3_anode_value value;
        uint32_t next;
        uint32_t offset;
        if (++steps > MAX_CHAIN_STEPS || !anode_get(volume, current, &value, error)) return false;
        next = value.next;
        for (offset = 0u; offset < value.clustersize; ++offset) {
            if (!reserved_set_free(volume, value.blocknr + offset, true, error)) return false;
        }
        if (!anode_free(volume, current, error)) return false;
        current = next;
    }
    return true;
}

static bool remove_internal(struct pfs3_volume *volume, const char *path,
                            bool recursive, struct pfs3_error *error)
{
    struct pfs3_directory parent = {0};
    struct pfs3_directory child = {0};
    struct pfs3_record record;
    char name[PFS3_MAX_NAME + 1u];
    int index;
    size_t move;
    if (!locate_record(volume, path, &parent, &index, name, true, error)) return false;
    record = parent.records[index];
    if (!record_mutation_supported(volume, &record, error)) goto fail;
    if (pfs3_type_is_directory(record.type)) {
        if (!directory_load(volume, record.anode, &child, true, error)) goto fail;
        if (child.count && !recursive) {
            werror(error, "directory is not empty");
            goto fail;
        }
        while (child.count) {
            char subpath[PFS3_MAX_PATH];
            int length = snprintf(subpath, sizeof(subpath), "%s/%s",
                                  path, child.records[0].name);
            if (length < 0 || (size_t)length >= sizeof(subpath) ||
                !remove_internal(volume, subpath, true, error)) goto fail;
            directory_reset(&child);
            if (!directory_load(volume, record.anode, &child, true, error)) goto fail;
        }
    } else if (!pfs3_type_is_file(record.type)) {
        werror(error, "unsupported object type for deletion");
        goto fail;
    }

    for (move = (size_t)index; move + 1u < parent.count; ++move) {
        parent.records[move] = parent.records[move + 1u];
    }
    parent.count--;
    if (!directory_save(volume, &parent, error)) goto fail;

    if (pfs3_type_is_directory(record.type)) {
        if (!free_directory_chain(volume, record.anode, error)) goto fail;
    } else {
        struct pfs3_chain chain = {0};
        if (!chain_load(volume, record.anode, &chain, error) ||
            !chain_release(volume, &chain, true, true, error)) {
            chain_reset(&chain);
            goto fail;
        }
        chain_reset(&chain);
    }
    directory_reset(&child);
    directory_reset(&parent);
    return true;
fail:
    directory_reset(&child);
    directory_reset(&parent);
    return false;
}

static bool pfs3_remove_object_impl(struct pfs3_volume *volume, const char *path,
                        bool recursive, struct pfs3_error *error)
{
    if (!require_writable(volume, error)) return false;
    return remove_internal(volume, path, recursive, error);
}

static bool directory_is_descendant(struct pfs3_volume *volume,
                                    uint32_t candidate_parent,
                                    uint32_t directory_anode,
                                    struct pfs3_error *error)
{
    uint32_t current = candidate_parent;
    uint32_t steps = 0u;
    while (current && current != PFS3_ANODE_ROOTDIR) {
        struct pfs3_directory directory = {0};
        uint32_t parent;
        if (current == directory_anode) return true;
        if (++steps > MAX_CHAIN_STEPS ||
            !directory_load(volume, current, &directory, false, error)) return true;
        parent = directory.parent;
        directory_reset(&directory);
        current = parent;
    }
    return current == directory_anode;
}

static bool pfs3_rename_object_impl(struct pfs3_volume *volume, const char *old_path,
                        const char *new_path, struct pfs3_error *error)
{
    struct pfs3_directory source = {0};
    struct pfs3_directory destination = {0};
    struct pfs3_record record;
    char old_name[PFS3_MAX_NAME + 1u];
    char new_parent[PFS3_MAX_PATH];
    char new_name[PFS3_MAX_NAME + 1u];
    uint32_t destination_anode;
    int source_index;
    int destination_index;
    size_t move;

    if (!require_writable(volume, error) ||
        !locate_record(volume, old_path, &source, &source_index, old_name, true, error) ||
        !split_parent(volume, new_path, new_parent, new_name, error) ||
        !resolve_directory_anode(volume, new_parent, &destination_anode, error)) goto fail;
    record = source.records[source_index];
    if (!record_mutation_supported(volume, &record, error)) goto fail;
    if (pfs3_type_is_directory(record.type) &&
        directory_is_descendant(volume, destination_anode, record.anode, error)) {
        if (!error->message[0]) werror(error, "cannot move a directory into itself or a descendant");
        goto fail;
    }
    snprintf(record.name, sizeof(record.name), "%s", new_name);
    if (!directory_record_fits(volume, &record, error)) goto fail;
    if (source.anode == destination_anode) {
        destination_index = directory_find(&source, new_name);
        if (destination_index >= 0 && destination_index != source_index) {
            werror(error, "destination already exists");
            goto fail;
        }
        source.records[source_index] = record;
        if (!directory_save(volume, &source, error)) goto fail;
        directory_reset(&source);
        return true;
    }
    if (!directory_load(volume, destination_anode, &destination, true, error)) goto fail;
    if (directory_find(&destination, new_name) >= 0) {
        werror(error, "destination already exists");
        goto fail;
    }
    if (!directory_push_record(&destination, &record, error) ||
        !directory_save(volume, &destination, error)) goto fail;
    for (move = (size_t)source_index; move + 1u < source.count; ++move) {
        source.records[move] = source.records[move + 1u];
    }
    source.count--;
    if (!directory_save(volume, &source, error)) goto fail;
    if (pfs3_type_is_directory(record.type)) {
        struct pfs3_directory moved = {0};
        if (!directory_load(volume, record.anode, &moved, true, error)) goto fail;
        moved.parent = destination_anode;
        if (!directory_save(volume, &moved, error)) {
            directory_reset(&moved);
            goto fail;
        }
        directory_reset(&moved);
    }
    directory_reset(&destination);
    directory_reset(&source);
    return true;
fail:
    directory_reset(&destination);
    directory_reset(&source);
    return false;
}

static bool pfs3_set_comment_impl(struct pfs3_volume *volume, const char *path,
                      const char *comment, struct pfs3_error *error)
{
    struct pfs3_directory directory = {0};
    char name[PFS3_MAX_NAME + 1u];
    int index;
    bool ok;
    if (!comment || strlen(comment) > 255u) {
        werror(error, "comment is longer than 255 bytes");
        return false;
    }
    if (!require_writable(volume, error) ||
        !locate_record(volume, path, &directory, &index, name, true, error)) return false;
    snprintf(directory.records[index].comment,
             sizeof(directory.records[index].comment), "%s", comment);
    if (!directory_record_fits(volume, &directory.records[index], error)) {
        directory_reset(&directory);
        return false;
    }
    ok = directory_save(volume, &directory, error);
    directory_reset(&directory);
    return ok;
}

static bool pfs3_set_protection_impl(struct pfs3_volume *volume, const char *path,
                         uint8_t protection, struct pfs3_error *error)
{
    struct pfs3_directory directory = {0};
    char name[PFS3_MAX_NAME + 1u];
    int index;
    bool ok;
    if (!require_writable(volume, error) ||
        !locate_record(volume, path, &directory, &index, name, true, error)) return false;
    directory.records[index].protection = protection;
    ok = directory_save(volume, &directory, error);
    directory_reset(&directory);
    return ok;
}

bool pfs3_sync(struct pfs3_volume *volume, struct pfs3_error *error)
{
    if (!volume) { werror(error, "volume is not open"); return false; }
    return pfs3_storage_sync(volume->image, error);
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

static void u32set_reset(struct u32set *set)
{
    free(set->keys);
    free(set->used);
    memset(set, 0, sizeof(*set));
}

static bool u32set_rehash(struct u32set *set, size_t capacity,
                          struct pfs3_error *error)
{
    uint32_t *keys = calloc(capacity, sizeof(*keys));
    uint8_t *used = calloc(capacity, sizeof(*used));
    size_t index;
    if (!keys || !used) {
        free(keys);
        free(used);
        werror(error, "out of memory tracking anodes");
        return false;
    }
    for (index = 0u; index < set->capacity; ++index) {
        if (set->used[index]) {
            size_t slot = hash_u32(set->keys[index]) & (capacity - 1u);
            while (used[slot]) slot = (slot + 1u) & (capacity - 1u);
            used[slot] = 1u;
            keys[slot] = set->keys[index];
        }
    }
    free(set->keys);
    free(set->used);
    set->keys = keys;
    set->used = used;
    set->capacity = capacity;
    return true;
}

static bool u32set_add(struct u32set *set, uint32_t value, bool *already,
                       struct pfs3_error *error)
{
    size_t slot;
    if (!set->capacity && !u32set_rehash(set, 1024u, error)) return false;
    if ((set->count + 1u) * 10u >= set->capacity * 7u &&
        !u32set_rehash(set, set->capacity * 2u, error)) return false;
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

struct verify_state {
    struct pfs3_volume *volume;
    struct pfs3_error *error;
    struct u32set anodes;
    bool *data_used;
    bool *reserved_used;
    uint32_t data_total;
    uint32_t reserved_total;
};

static bool verify_directory(struct verify_state *state, uint32_t anode_number)
{
    struct pfs3_directory directory = {0};
    size_t index;
    bool already;
    if (!u32set_add(&state->anodes, anode_number, &already, state->error) || already) {
        if (already) werror(state->error, "duplicate or cyclic directory anode %" PRIu32,
                            anode_number);
        return false;
    }
    if (!directory_load(state->volume, anode_number, &directory, true, state->error)) return false;
    for (index = 0u; index < directory.block_count; ++index) {
        uint32_t block = directory.blocks[index].blocknr;
        uint32_t reserved_index;
        if (index && directory.blocks[index].anode != directory.blocks[index - 1u].anode) {
            if (!u32set_add(&state->anodes, directory.blocks[index].anode,
                            &already, state->error) || already) {
                if (already) werror(state->error, "duplicate directory-chain anode %" PRIu32,
                                    directory.blocks[index].anode);
                directory_reset(&directory);
                return false;
            }
        }
        if (block < state->volume->root.first_reserved ||
            block > state->volume->root.last_reserved ||
            (block - state->volume->root.first_reserved) %
             state->volume->reserved_cluster != 0u) {
            werror(state->error, "invalid directory reserved block %" PRIu32, block);
            directory_reset(&directory);
            return false;
        }
        reserved_index = (block - state->volume->root.first_reserved) /
                         state->volume->reserved_cluster;
        if (reserved_index >= state->reserved_total || state->reserved_used[reserved_index]) {
            werror(state->error, "duplicate directory reserved block %" PRIu32, block);
            directory_reset(&directory);
            return false;
        }
        state->reserved_used[reserved_index] = true;
    }
    for (index = 0u; index < directory.count; ++index) {
        size_t compare;
        struct pfs3_record *record = &directory.records[index];
        for (compare = index + 1u; !directory.indexing && compare < directory.count; ++compare) {
            const char *other = directory.records[compare].name;
            if (strcasecmp(record->name, other) == 0) {
                werror(state->error, "duplicate name '%s'", record->name);
                directory_reset(&directory);
                return false;
            }
        }
        if (pfs3_type_is_directory(record->type)) {
            if (!verify_directory(state, record->anode)) {
                directory_reset(&directory);
                return false;
            }
        } else if (pfs3_type_is_file(record->type)) {
            struct pfs3_chain chain = {0};
            size_t extent;
            uint64_t needed = (record->size + state->volume->fs_block_size - 1u) /
                              state->volume->fs_block_size;
            if (!chain_load(state->volume, record->anode, &chain, state->error) ||
                chain.total_blocks < needed) {
                chain_reset(&chain);
                directory_reset(&directory);
                return false;
            }
            for (extent = 0u; extent < chain.count; ++extent) {
                uint32_t offset;
                if (!u32set_add(&state->anodes, chain.items[extent].anode,
                                &already, state->error) || already) {
                    if (already) werror(state->error, "duplicate file anode %" PRIu32,
                                        chain.items[extent].anode);
                    chain_reset(&chain);
                    directory_reset(&directory);
                    return false;
                }
                for (offset = 0u; offset < chain.items[extent].count; ++offset) {
                    uint32_t block = chain.items[extent].start + offset;
                    uint32_t data_index;
                    if (block <= state->volume->root.last_reserved ||
                        block >= state->volume->root.disksize_blocks) {
                        werror(state->error, "file '%s' extent is outside data area",
                               record->name);
                        chain_reset(&chain);
                        directory_reset(&directory);
                        return false;
                    }
                    data_index = block - (state->volume->root.last_reserved + 1u);
                    if (data_index >= state->data_total || state->data_used[data_index]) {
                        werror(state->error, "overlapping data block in '%s'", record->name);
                        chain_reset(&chain);
                        directory_reset(&directory);
                        return false;
                    }
                    state->data_used[data_index] = true;
                }
            }
            chain_reset(&chain);
        } else {
            werror(state->error, "unsupported object type %d", record->type);
            directory_reset(&directory);
            return false;
        }
    }
    directory_reset(&directory);
    return true;
}

bool pfs3_verify(struct pfs3_volume *volume, struct pfs3_error *error)
{
    struct verify_state state;
    struct bitmap_cache cache = {0};
    uint32_t index;
    uint32_t free_count = 0u;
    bool free_bit;
    memset(&state, 0, sizeof(state));
    if (!require_supported(volume, error)) return false;
    state.volume = volume;
    state.error = error;
    state.data_total = volume->root.disksize_blocks - (volume->root.last_reserved + 1u);
    state.reserved_total = reserved_cluster_count(volume);
    state.data_used = calloc(state.data_total ? state.data_total : 1u, sizeof(bool));
    state.reserved_used = calloc(state.reserved_total ? state.reserved_total : 1u, sizeof(bool));
    if (!state.data_used || !state.reserved_used) {
        werror(error, "out of memory verifying image");
        goto fail;
    }
    if (!verify_directory(&state, PFS3_ANODE_ROOTDIR)) goto fail;
    for (index = 0u; index < state.data_total; ++index) {
        if (!bitmap_get(volume, &cache, volume->root.last_reserved + 1u + index,
                        &free_bit, error)) goto fail;
        if (free_bit) free_count++;
        if (free_bit == state.data_used[index]) {
            werror(error, "data bitmap mismatch at block %" PRIu32,
                   volume->root.last_reserved + 1u + index);
            goto fail;
        }
    }
    if (free_count != volume->root.blocks_free) {
        werror(error, "root free count %" PRIu32 " != bitmap free count %" PRIu32,
               volume->root.blocks_free, free_count);
        goto fail;
    }
    for (index = 0u; index < state.reserved_total; ++index) {
        if (!reserved_bitmap_bit(volume, index, &free_bit, error)) goto fail;
        if (state.reserved_used[index] && free_bit) {
            werror(error, "directory reserved cluster %" PRIu32 " is marked free", index);
            goto fail;
        }
    }
    u32set_reset(&state.anodes);
    free(state.data_used);
    free(state.reserved_used);
    return true;
fail:
    u32set_reset(&state.anodes);
    free(state.data_used);
    free(state.reserved_used);
    return false;
}

static bool file_write_at(FILE *file, uint64_t offset, const void *buffer,
                          size_t length, struct pfs3_error *error)
{
    if (fseeko(file, (off_t)offset, SEEK_SET) != 0 ||
        fwrite(buffer, 1u, length, file) != length) {
        werror(error, "format write failed at %" PRIu64 ": %s",
               offset, strerror(errno));
        return false;
    }
    return true;
}

static void lab_reserved_set(uint8_t root[LAB_RESERVED_BLOCK], uint32_t cluster,
                             bool free_bit)
{
    uint32_t word = cluster / 32u;
    uint32_t bit = cluster % 32u;
    size_t offset = 512u + 12u + (size_t)word * 4u;
    uint32_t value = rd32(root + offset);
    uint32_t mask = 0x80000000u >> bit;
    value = free_bit ? value | mask : value & ~mask;
    wr32(root + offset, value);
}

bool pfs3_lab_format(const char *path, uint64_t size_bytes,
                     const char *volume_name, struct pfs3_error *error)
{
    FILE *file = NULL;
    int descriptor;
    uint32_t total_blocks;
    uint32_t data_blocks;
    uint32_t bits_per;
    uint32_t bitmap_count;
    const uint32_t last_reserved = size_bytes > (64ull << 20) ? 511u : LAB_LAST_RESERVED;
    const uint32_t num_reserved = (last_reserved - LAB_FIRST_RESERVED + 1u)/2u;
    uint32_t bitmap_index_block = 4u;
    uint32_t bitmap_first = 6u;
    uint32_t index_block;
    uint32_t anode_block;
    uint32_t root_directory_block;
    uint8_t root[LAB_RESERVED_BLOCK];
    uint8_t block[LAB_RESERVED_BLOCK];
    uint8_t boot[LAB_FS_BLOCK];
    uint32_t index;
    uint32_t used_reserved = 0u;
    struct stat status;
    uint16_t day;
    uint16_t minute;
    uint16_t tick;
    size_t name_length;

    if (!path || size_bytes < LAB_MIN_SIZE || size_bytes > LAB_MAX_SIZE ||
        size_bytes % LAB_FS_BLOCK != 0u) {
        werror(error, "lab image size must be 8-900 MiB and a multiple of 512 bytes");
        return false;
    }
    if (lstat(path, &status) == 0 && !S_ISREG(status.st_mode)) {
        werror(error, "refusing to replace non-regular path '%s'", path);
        return false;
    }
    total_blocks = (uint32_t)(size_bytes / LAB_FS_BLOCK);
    if (total_blocks <= last_reserved + 1u) {
        werror(error, "lab image is too small");
        return false;
    }
    data_blocks = total_blocks - (last_reserved + 1u);
    bits_per = ((LAB_RESERVED_BLOCK - 12u) / 4u) * 32u;
    bitmap_count = (data_blocks + bits_per - 1u) / bits_per;
    if (!bitmap_count || bitmap_count > 250u) {
        werror(error, "lab image needs unsupported bitmap count");
        return false;
    }
    index_block = bitmap_first + bitmap_count * LAB_RESERVED_CLUSTER;
    anode_block = index_block + LAB_RESERVED_CLUSTER;
    root_directory_block = anode_block + LAB_RESERVED_CLUSTER;
    if (root_directory_block > last_reserved) {
        werror(error, "lab metadata does not fit reserved area");
        return false;
    }
    descriptor = open(path, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (descriptor < 0) {
        werror(error, "cannot exclusively create new lab image '%s': %s", path, strerror(errno));
        return false;
    }
    if (flock(descriptor, LOCK_EX | LOCK_NB) != 0 ||
        (file = fdopen(descriptor, "w+b")) == NULL) {
        close(descriptor); unlink(path);

        werror(error, "cannot create '%s': %s", path, strerror(errno));
        return false;
    }
    descriptor = fileno(file);
    if (ftruncate(descriptor, (off_t)size_bytes) != 0) {
        werror(error, "cannot size lab image: %s", strerror(errno));
        goto fail;
    }
    memset(boot, 0, sizeof(boot));
    wr32(boot, PFS3_ID_PFS1);
    if (!file_write_at(file, 0u, boot, sizeof(boot), error)) goto fail;

    memset(root, 0, sizeof(root));
    amiga_now(&day, &minute, &tick);
    wr32(root, PFS3_ID_PFS1);
    wr32(root + 4u, PFS3_MODE_HARDDISK | PFS3_MODE_SIZEFIELD |
                         PFS3_MODE_DATESTAMP | PFS3_MODE_LONGFN);
    wr32(root + 8u, 1u);
    wr16(root + 12u, day);
    wr16(root + 14u, minute);
    wr16(root + 16u, tick);
    name_length = volume_name ? strlen(volume_name) : 0u;
    if (name_length > PFS3_MAX_VOLUME_NAME) name_length = PFS3_MAX_VOLUME_NAME;
    root[20u] = (uint8_t)name_length;
    if (name_length) memcpy(root + 21u, volume_name, name_length);
    wr32(root + 52u, last_reserved);
    wr32(root + 56u, LAB_FIRST_RESERVED);
    wr16(root + 64u, LAB_RESERVED_BLOCK);
    wr16(root + 66u, LAB_RESERVED_CLUSTER);
    wr32(root + 68u, data_blocks);
    wr32(root + 72u, data_blocks / 20u);
    wr32(root + 84u, total_blocks);
    wr32(root + 92u, LAB_MARKER);
    wr32(root + 96u, bitmap_index_block);
    wr32(root + 116u, index_block);
    wr16(root + 512u, ID_BMBLK);
    wr32(root + 512u + 8u, 0u);
    for (index = 0u; index < num_reserved; ++index) {
        lab_reserved_set(root, index, true);
    }
    lab_reserved_set(root, 0u, false);
    used_reserved++;
    lab_reserved_set(root, (bitmap_index_block - LAB_FIRST_RESERVED) /
                           LAB_RESERVED_CLUSTER, false);
    used_reserved++;
    for (index = 0u; index < bitmap_count; ++index) {
        lab_reserved_set(root,
                         (bitmap_first + index * LAB_RESERVED_CLUSTER - LAB_FIRST_RESERVED) /
                         LAB_RESERVED_CLUSTER, false);
        used_reserved++;
    }
    lab_reserved_set(root, (index_block - LAB_FIRST_RESERVED) /
                           LAB_RESERVED_CLUSTER, false);
    used_reserved++;
    lab_reserved_set(root, (anode_block - LAB_FIRST_RESERVED) /
                           LAB_RESERVED_CLUSTER, false);
    used_reserved++;
    lab_reserved_set(root, (root_directory_block - LAB_FIRST_RESERVED) /
                           LAB_RESERVED_CLUSTER, false);
    used_reserved++;
    wr32(root + 60u, num_reserved - used_reserved);
    if (!file_write_at(file, (uint64_t)ROOT_BLOCK_NUMBER * LAB_FS_BLOCK,
                       root, sizeof(root), error)) goto fail;

    memset(block, 0, sizeof(block));
    wr16(block, ID_BMIBLK);
    for (index = 0u; index < bitmap_count; ++index) {
        wr32(block + 12u + (size_t)index * 4u,
             bitmap_first + index * LAB_RESERVED_CLUSTER);
    }
    if (!file_write_at(file, (uint64_t)bitmap_index_block * LAB_FS_BLOCK,
                       block, sizeof(block), error)) goto fail;

    for (index = 0u; index < bitmap_count; ++index) {
        uint32_t bit;
        uint32_t start = index * bits_per;
        uint32_t end = start + bits_per;
        if (end > data_blocks) end = data_blocks;
        memset(block, 0, sizeof(block));
        wr16(block, ID_BMBLK);
        wr32(block + 8u, index);
        for (bit = start; bit < end; ++bit) {
            uint32_t local = bit - start;
            uint32_t word = local / 32u;
            uint32_t mask = 0x80000000u >> (local % 32u);
            wr32(block + 12u + (size_t)word * 4u,
                 rd32(block + 12u + (size_t)word * 4u) | mask);
        }
        if (!file_write_at(file,
                           (uint64_t)(bitmap_first + index * LAB_RESERVED_CLUSTER) *
                           LAB_FS_BLOCK, block, sizeof(block), error)) goto fail;
    }

    memset(block, 0, sizeof(block));
    wr16(block, ID_IBLK);
    wr32(block + 12u, anode_block);
    if (!file_write_at(file, (uint64_t)index_block * LAB_FS_BLOCK,
                       block, sizeof(block), error)) goto fail;

    memset(block, 0, sizeof(block));
    wr16(block, ID_ABLK);
    wr32(block + 16u + PFS3_ANODE_ROOTDIR * 12u, 1u);
    wr32(block + 16u + PFS3_ANODE_ROOTDIR * 12u + 4u, root_directory_block);
    if (!file_write_at(file, (uint64_t)anode_block * LAB_FS_BLOCK,
                       block, sizeof(block), error)) goto fail;

    memset(block, 0, sizeof(block));
    wr16(block, ID_DBLK);
    wr32(block + 12u, PFS3_ANODE_ROOTDIR);
    if (!file_write_at(file, (uint64_t)root_directory_block * LAB_FS_BLOCK,
                       block, sizeof(block), error)) goto fail;
    if (fflush(file) != 0 || fsync(descriptor) != 0) {
        werror(error, "cannot sync lab image: %s", strerror(errno));
        goto fail;
    }
    fclose(file);
    return true;
fail:
    if (file) fclose(file);
    remove(path);
    return false;
}

/* The outer transaction makes removal + move atomic, including allocation
 * updates. Open file identities are retained separately by the FUSE adapter. */
static bool pfs3_rename_replace_impl(struct pfs3_volume *v, const char *from,
                                    const char *to, bool replace,
                                    struct pfs3_error *error)
{
    struct pfs3_directory src = {0}, dst = {0};
    char old_name[PFS3_MAX_NAME + 1], new_name[PFS3_MAX_NAME + 1];
    char parent[PFS3_MAX_PATH];
    uint32_t parent_anode;
    int si, di;
    bool ok = false;
    if (!require_writable(v, error) ||
        !locate_record(v, from, &src, &si, old_name, true, error) ||
        !split_parent(v, to, parent, new_name, error) ||
        !resolve_directory_anode(v, parent, &parent_anode, error) ||
        !directory_load(v, parent_anode, &dst, true, error)) goto done;
    if (pfs3_type_is_directory(src.records[si].type) &&
        directory_is_descendant(v, parent_anode, src.records[si].anode, error)) {
        werror(error, "cannot move a directory into itself or a descendant"); goto done;
    }
    di = directory_find(&dst, new_name);
    if (di >= 0) {
        bool same = src.records[si].anode == dst.records[di].anode;
        bool src_dir = pfs3_type_is_directory(src.records[si].type);
        bool dst_dir = pfs3_type_is_directory(dst.records[di].type);
        if (!replace) { werror(error, "destination already exists"); goto done; }
        if (!same) {
            if (src_dir != dst_dir) {
                werror(error, dst_dir ? "destination is a directory" : "destination is not a directory");
                goto done;
            }
            if (!pfs3_remove_object(v, to, false, error)) goto done;
        }
    }
    ok = pfs3_rename_object(v, from, to, error);
done:
    directory_reset(&src); directory_reset(&dst);
    return ok;
}

bool pfs3_write_file(struct pfs3_volume *volume, const char *path, const void *data, size_t size, bool overwrite, struct pfs3_error *error)
{
    struct pfs3_error local = {{0}};
    bool ok;
    if (!error) error = &local;
    error->message[0] = '\0';
    if (!pfs3_transaction_begin(volume, error)) return false;
    ok = pfs3_write_file_impl(volume, path, data, size, overwrite, error);
    return pfs3_transaction_end(volume, ok, error);
}

bool pfs3_append_file(struct pfs3_volume *volume, const char *path, const void *data, size_t size, struct pfs3_error *error)
{
    struct pfs3_error local = {{0}};
    bool ok;
    if (!error) error = &local;
    error->message[0] = '\0';
    if (!pfs3_transaction_begin(volume, error)) return false;
    ok = edit_range(volume,path,0,data,size,false,true,error);
    return pfs3_transaction_end(volume, ok, error);
}

bool pfs3_truncate_file(struct pfs3_volume *volume, const char *path, uint64_t size, struct pfs3_error *error)
{
    struct pfs3_error local = {{0}};
    bool ok;
    if (!error) error = &local;
    error->message[0] = '\0';
    if (!pfs3_transaction_begin(volume, error)) return false;
    ok = edit_range(volume,path,size,NULL,0,true,false,error);
    return pfs3_transaction_end(volume, ok, error);
}

bool pfs3_make_directory(struct pfs3_volume *volume, const char *path, struct pfs3_error *error)
{
    struct pfs3_error local = {{0}};
    bool ok;
    if (!error) error = &local;
    error->message[0] = '\0';
    if (!pfs3_transaction_begin(volume, error)) return false;
    ok = pfs3_make_directory_impl(volume, path, error);
    return pfs3_transaction_end(volume, ok, error);
}

bool pfs3_remove_object(struct pfs3_volume *volume, const char *path, bool recursive, struct pfs3_error *error)
{
    struct pfs3_error local = {{0}};
    bool ok;
    if (!error) error = &local;
    error->message[0] = '\0';
    if (!pfs3_transaction_begin(volume, error)) return false;
    ok = pfs3_remove_object_impl(volume, path, recursive, error);
    return pfs3_transaction_end(volume, ok, error);
}

bool pfs3_rename_object(struct pfs3_volume *volume, const char *old_path, const char *new_path, struct pfs3_error *error)
{
    struct pfs3_error local = {{0}};
    bool ok;
    if (!error) error = &local;
    error->message[0] = '\0';
    if (!pfs3_transaction_begin(volume, error)) return false;
    ok = pfs3_rename_object_impl(volume, old_path, new_path, error);
    return pfs3_transaction_end(volume, ok, error);
}

bool pfs3_rename_replace(struct pfs3_volume *volume, const char *old_path, const char *new_path, bool replace, struct pfs3_error *error)
{
    struct pfs3_error local = {{0}};
    bool ok;
    if (!error) error = &local;
    error->message[0] = '\0';
    if (!pfs3_transaction_begin(volume, error)) return false;
    ok = pfs3_rename_replace_impl(volume, old_path, new_path, replace, error);
    return pfs3_transaction_end(volume, ok, error);
}

bool pfs3_set_comment(struct pfs3_volume *volume, const char *path, const char *comment, struct pfs3_error *error)
{
    struct pfs3_error local = {{0}};
    bool ok;
    if (!error) error = &local;
    error->message[0] = '\0';
    if (!pfs3_transaction_begin(volume, error)) return false;
    ok = pfs3_set_comment_impl(volume, path, comment, error);
    return pfs3_transaction_end(volume, ok, error);
}

bool pfs3_set_protection(struct pfs3_volume *volume, const char *path, uint8_t protection, struct pfs3_error *error)
{
    struct pfs3_error local = {{0}};
    bool ok;
    if (!error) error = &local;
    error->message[0] = '\0';
    if (!pfs3_transaction_begin(volume, error)) return false;
    ok = pfs3_set_protection_impl(volume, path, protection, error);
    return pfs3_transaction_end(volume, ok, error);
}
