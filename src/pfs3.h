#ifndef PFS3_H
#define PFS3_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define PFS3_LINUX_VERSION "0.19.0-dev1"

#define PFS3_MAX_PARTITIONS 128
#define PFS3_MAX_NAME 108
#define PFS3_MAX_VOLUME_NAME 31
#define PFS3_MAX_PATH 1024

#define PFS3_ID_PFS1 0x50465301u
#define PFS3_ID_PFS2 0x50465302u
#define PFS3_ID_PFS3 0x50465303u
#define PFS3_MAX_STANDARD_FILE_SIZE UINT64_C(0xffffffff)
#define PFS3_MAX_LARGE_FILE_SIZE    UINT64_C(0x7fffffffff)

#define PFS3_MODE_HARDDISK         0x00000001u
#define PFS3_MODE_SPLITTED_ANODES  0x00000002u
#define PFS3_MODE_DIR_EXTENSION    0x00000004u
#define PFS3_MODE_DELDIR           0x00000008u
#define PFS3_MODE_SIZEFIELD        0x00000010u
#define PFS3_MODE_EXTENSION        0x00000020u
#define PFS3_MODE_DATESTAMP        0x00000040u
#define PFS3_MODE_SUPERINDEX       0x00000080u
#define PFS3_MODE_SUPERDELDIR      0x00000100u
#define PFS3_MODE_EXTROVING        0x00000200u
#define PFS3_MODE_LONGFN           0x00000400u
#define PFS3_MODE_LARGEFILE        0x00000800u
#define PFS3_MODE_INDEXING         0x00002000u

#define PFS3_ANODE_ROOTDIR 5u

struct pfs3_error {
    char message[512];
};

struct pfs3_storage;

struct pfs3_image {
    FILE *fp;
    uint64_t size_bytes;
    bool writable;
    char path[PFS3_MAX_PATH];
    /* Private storage state: rebuild ALL library consumers (ABI 1). */
    struct pfs3_storage *storage;
    bool poisoned;
    bool recovered;
};

struct pfs3_partition {
    unsigned index;
    char name[32];
    uint32_t flags;
    uint32_t dostype;
    uint32_t rdb_block_size;
    uint32_t fs_block_size;
    uint64_t offset_bytes;
    uint64_t size_bytes;
};

struct pfs3_open_options {
    bool raw;
    bool partition_set;
    unsigned partition_index;
    bool partition_name_set;
    char partition_name[32];
    bool offset_set;
    uint64_t offset_bytes;
    bool block_size_set;
    uint32_t block_size;
};

struct pfs3_root_info {
    uint32_t disk_type;
    uint32_t options;
    uint32_t datestamp;
    uint16_t creation_day;
    uint16_t creation_minute;
    uint16_t creation_tick;
    uint16_t protection;
    char volume_name[32];
    uint32_t last_reserved;
    uint32_t first_reserved;
    uint32_t reserved_free;
    uint16_t reserved_block_size;
    uint16_t root_cluster_blocks;
    uint32_t blocks_free;
    uint32_t always_free;
    uint32_t roving;
    uint32_t disksize_blocks; /* Logical blocks, normalized from the root size field. */
    uint32_t extension_block;
};

struct pfs3_volume {
    struct pfs3_image *image;
    struct pfs3_partition partition;
    struct pfs3_root_info root;
    uint32_t fs_block_size;
    uint32_t reserved_block_size;
    uint32_t reserved_cluster;
    uint32_t anodes_per_block;
    uint32_t indexes_per_block;
    bool split_anodes;
    bool super_index;
    bool dir_extension;
    bool large_file;
    bool lab_write_profile;
    uint32_t anode_roving_sequence;
    bool anode_roving_valid;
    uint32_t small_index_blocks[99];
    uint32_t super_index_blocks[16];
};

struct pfs3_dir_entry {
    int8_t type;
    uint32_t anode;
    uint64_t size;
    uint16_t creation_day;
    uint16_t creation_minute;
    uint16_t creation_tick;
    uint8_t protection;
    char name[PFS3_MAX_NAME + 1];
    char comment[256];
};

typedef int (*pfs3_list_callback)(const struct pfs3_dir_entry *entry, void *userdata);

bool pfs3_image_open(struct pfs3_image *image, const char *path, struct pfs3_error *error);
bool pfs3_image_open_rw(struct pfs3_image *image, const char *path, struct pfs3_error *error);
void pfs3_image_close(struct pfs3_image *image);

int pfs3_scan_partitions(struct pfs3_image *image,
                         struct pfs3_partition *partitions,
                         size_t capacity,
                         struct pfs3_error *error);

bool pfs3_volume_open(struct pfs3_volume *volume,
                      struct pfs3_image *image,
                      const struct pfs3_open_options *options,
                      struct pfs3_error *error);

bool pfs3_list_directory(struct pfs3_volume *volume,
                         uint32_t directory_anode,
                         pfs3_list_callback callback,
                         void *userdata,
                         struct pfs3_error *error);

bool pfs3_lookup_path(struct pfs3_volume *volume,
                      const char *path,
                      struct pfs3_dir_entry *entry,
                      bool *is_root,
                      struct pfs3_error *error);

bool pfs3_extract_file(struct pfs3_volume *volume,
                       const struct pfs3_dir_entry *entry,
                       const char *output_path,
                       struct pfs3_error *error);

/* Read and validate every data block in a file without writing output. */
bool pfs3_validate_file(struct pfs3_volume *volume,
                        const struct pfs3_dir_entry *entry,
                        struct pfs3_error *error);

/* Experimental write API for disposable PFS1/PFS2 HDF copies.
 * Never write an image concurrently with Amiberry or another process. */
/* A zero limit indicates an unsupported file-size format. */
uint64_t pfs3_file_size_limit(const struct pfs3_volume *volume);
bool pfs3_volume_write_supported(const struct pfs3_volume *volume,
                                 struct pfs3_error *error);
bool pfs3_lab_format(const char *path, uint64_t size_bytes, const char *volume_name,
                     struct pfs3_error *error);
/* Exact ranges on an existing regular file. Serialize calls per volume.
 * Reads crossing EOF fail. Write in bounded chunks, each committed separately. */
bool pfs3_read_range(struct pfs3_volume *, const char *, uint64_t, void *, size_t, struct pfs3_error *);
bool pfs3_write_range(struct pfs3_volume *, const char *, uint64_t, const void *, size_t, struct pfs3_error *);
bool pfs3_read_file(struct pfs3_volume *volume, const char *path,
                    uint8_t **data, size_t *size, struct pfs3_error *error);
bool pfs3_write_file(struct pfs3_volume *volume, const char *path,
                     const void *data, size_t size, bool overwrite,
                     struct pfs3_error *error);
bool pfs3_append_file(struct pfs3_volume *volume, const char *path,
                      const void *data, size_t size, struct pfs3_error *error);
bool pfs3_truncate_file(struct pfs3_volume *volume, const char *path,
                        uint64_t size, struct pfs3_error *error);
bool pfs3_make_directory(struct pfs3_volume *volume, const char *path,
                         struct pfs3_error *error);
bool pfs3_remove_object(struct pfs3_volume *volume, const char *path, bool recursive,
                        struct pfs3_error *error);
bool pfs3_rename_object(struct pfs3_volume *volume, const char *old_path,
                        const char *new_path, struct pfs3_error *error);
/* Atomic replacement; the legacy rename function remains no-replace. */
bool pfs3_rename_replace(struct pfs3_volume *volume, const char *old_path,
                         const char *new_path, bool replace,
                         struct pfs3_error *error);
bool pfs3_set_comment(struct pfs3_volume *volume, const char *path,
                      const char *comment, struct pfs3_error *error);
bool pfs3_set_protection(struct pfs3_volume *volume, const char *path,
                         uint8_t protection, struct pfs3_error *error);
bool pfs3_verify(struct pfs3_volume *volume, struct pfs3_error *error);
bool pfs3_sync(struct pfs3_volume *volume, struct pfs3_error *error);

const char *pfs3_type_name(int8_t type);
bool pfs3_type_is_directory(int8_t type);
bool pfs3_type_is_file(int8_t type);
void pfs3_format_dostype(uint32_t dostype, char out[16]);

#endif
