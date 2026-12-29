#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L

#include "pfs3.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct cli_args {
    struct pfs3_open_options open;
    const char *positionals[4];
    int positional_count;
};

static void usage(FILE *stream)
{
    fprintf(stream,
        "pfs3tool - native read-only PFS3 Linux proof of concept\n\n"
        "Usage:\n"
        "  pfs3tool partitions IMAGE\n"
        "  pfs3tool info IMAGE [options]\n"
        "  pfs3tool ls IMAGE [PATH] [options]\n"
        "  pfs3tool tree IMAGE [PATH] [options]\n"
        "  pfs3tool verify IMAGE [options]\n"
        "  pfs3tool extract IMAGE PFS_PATH OUTPUT [options]\n\n"
        "Options:\n"
        "  --partition N          select 1-based RDB partition\n"
        "  --partition-name NAME  select RDB partition by device name\n"
        "  --raw                  treat IMAGE as a raw PFS3 partition\n"
        "  --offset BYTES         raw partition byte offset\n"
        "  --block-size BYTES     override filesystem logical block size\n"
        "  -h, --help             show this help\n\n"
        "verify performs a complete read-only directory and file-data scan.\n"
        "The prototype never writes to the image.\n");
}

static bool parse_u64(const char *text, uint64_t *value)
{
    char *end;
    unsigned long long parsed;
    errno = 0;
    parsed = strtoull(text, &end, 0);
    if (errno || !*text || *end) return false;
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

static bool parse_command_args(int argc, char **argv, int start, struct cli_args *out)
{
    int i;
    memset(out, 0, sizeof(*out));
    for (i = start; i < argc; ++i) {
        const char *arg = argv[i];
        if (strcmp(arg, "--partition") == 0) {
            uint32_t value;
            if (++i >= argc || !parse_u32(argv[i], &value) || value == 0) {
                fprintf(stderr, "invalid --partition value\n");
                return false;
            }
            out->open.partition_set = true;
            out->open.partition_index = value;
        } else if (strcmp(arg, "--partition-name") == 0) {
            if (++i >= argc || strlen(argv[i]) >= sizeof(out->open.partition_name)) {
                fprintf(stderr, "invalid --partition-name value\n");
                return false;
            }
            out->open.partition_name_set = true;
            snprintf(out->open.partition_name, sizeof(out->open.partition_name), "%s", argv[i]);
        } else if (strcmp(arg, "--raw") == 0) {
            out->open.raw = true;
        } else if (strcmp(arg, "--offset") == 0) {
            if (++i >= argc || !parse_u64(argv[i], &out->open.offset_bytes)) {
                fprintf(stderr, "invalid --offset value\n");
                return false;
            }
            out->open.offset_set = true;
        } else if (strcmp(arg, "--block-size") == 0) {
            if (++i >= argc || !parse_u32(argv[i], &out->open.block_size)) {
                fprintf(stderr, "invalid --block-size value\n");
                return false;
            }
            out->open.block_size_set = true;
        } else if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            usage(stdout);
            exit(0);
        } else if (arg[0] == '-') {
            fprintf(stderr, "unknown option: %s\n", arg);
            return false;
        } else {
            if (out->positional_count >= (int)(sizeof(out->positionals) / sizeof(out->positionals[0]))) {
                fprintf(stderr, "too many positional arguments\n");
                return false;
            }
            out->positionals[out->positional_count++] = arg;
        }
    }
    if (out->open.partition_set && out->open.partition_name_set) {
        fprintf(stderr, "use either --partition or --partition-name, not both\n");
        return false;
    }
    return true;
}

static int open_for_command(const char *image_path,
                            const struct pfs3_open_options *options,
                            struct pfs3_image *image,
                            struct pfs3_volume *volume)
{
    struct pfs3_error error = {{0}};
    if (!pfs3_image_open(image, image_path, &error)) {
        fprintf(stderr, "error: %s\n", error.message);
        return 1;
    }
    if (!pfs3_volume_open(volume, image, options, &error)) {
        fprintf(stderr, "error: %s\n", error.message);
        pfs3_image_close(image);
        return 1;
    }
    return 0;
}

static int command_partitions(const char *image_path)
{
    struct pfs3_image image;
    struct pfs3_partition parts[PFS3_MAX_PARTITIONS];
    struct pfs3_error error = {{0}};
    int count, i;

    if (!pfs3_image_open(&image, image_path, &error)) {
        fprintf(stderr, "error: %s\n", error.message);
        return 1;
    }
    count = pfs3_scan_partitions(&image, parts, PFS3_MAX_PARTITIONS, &error);
    if (count < 0) {
        fprintf(stderr, "error: %s\n", error.message);
        pfs3_image_close(&image);
        return 1;
    }
    if (count == 0) {
        printf("No RDB found. The image may be a raw partition image.\n");
        pfs3_image_close(&image);
        return 0;
    }
    printf("#  Name             DosType       Block  Offset(bytes)     Size(bytes)       Flags\n");
    for (i = 0; i < count; ++i) {
        char dostype[16];
        pfs3_format_dostype(parts[i].dostype, dostype);
        printf("%-2u %-16s %-13s %-6" PRIu32 " %-17" PRIu64 " %-17" PRIu64 " 0x%08" PRIx32 "\n",
               parts[i].index, parts[i].name, dostype, parts[i].fs_block_size,
               parts[i].offset_bytes, parts[i].size_bytes, parts[i].flags);
    }
    pfs3_image_close(&image);
    return 0;
}

static void print_options(uint32_t options)
{
    struct option_name { uint32_t bit; const char *name; } names[] = {
        {PFS3_MODE_HARDDISK, "HARDDISK"},
        {PFS3_MODE_SPLITTED_ANODES, "SPLITTED_ANODES"},
        {PFS3_MODE_DIR_EXTENSION, "DIR_EXTENSION"},
        {PFS3_MODE_DELDIR, "DELDIR"},
        {PFS3_MODE_SIZEFIELD, "SIZEFIELD"},
        {PFS3_MODE_EXTENSION, "EXTENSION"},
        {PFS3_MODE_DATESTAMP, "DATESTAMP"},
        {PFS3_MODE_SUPERINDEX, "SUPERINDEX"},
        {PFS3_MODE_SUPERDELDIR, "SUPERDELDIR"},
        {PFS3_MODE_EXTROVING, "EXTROVING"},
        {PFS3_MODE_LONGFN, "LONGFN"},
        {PFS3_MODE_LARGEFILE, "LARGEFILE"},
        {PFS3_MODE_INDEXING, "INDEXING"}
    };
    size_t i;
    bool first = true;
    for (i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        if (options & names[i].bit) {
            printf("%s%s", first ? "" : ",", names[i].name);
            first = false;
        }
    }
    if (first) printf("none");
}

static int command_info(const char *image_path, const struct pfs3_open_options *options)
{
    struct pfs3_image image;
    struct pfs3_volume volume;
    char root_type[16];
    int rc = open_for_command(image_path, options, &image, &volume);
    if (rc) return rc;

    pfs3_format_dostype(volume.root.disk_type, root_type);
    printf("Image:                 %s\n", image.path);
    if (volume.partition.index)
        printf("Partition:             %s (#%u)\n", volume.partition.name, volume.partition.index);
    else
        printf("Partition:             %s\n", volume.partition.name);
    printf("Partition offset:      %" PRIu64 " bytes\n", volume.partition.offset_bytes);
    printf("Partition size:        %" PRIu64 " bytes\n", volume.partition.size_bytes);
    printf("Filesystem block:      %" PRIu32 " bytes\n", volume.fs_block_size);
    printf("Volume name:           %s\n", volume.root.volume_name);
    printf("Root disk type:        %s (0x%08" PRIx32 ")\n", root_type, volume.root.disk_type);
    printf("Options:               0x%08" PRIx32 " [", volume.root.options);
    print_options(volume.root.options);
    printf("]\n");
    printf("Reserved block:        %" PRIu32 " bytes (%" PRIu32 " filesystem blocks)\n",
           volume.reserved_block_size, volume.reserved_cluster);
    printf("Root block cluster:    %u filesystem blocks\n", volume.root.root_cluster_blocks);
    printf("Volume logical blocks: %" PRIu32 " blocks\n", volume.root.disksize_blocks);
    printf("Free blocks:           %" PRIu32 "\n", volume.root.blocks_free);
    printf("Always-free reserve:   %" PRIu32 "\n", volume.root.always_free);
    printf("Reserved range:        %" PRIu32 "..%" PRIu32 "\n",
           volume.root.first_reserved, volume.root.last_reserved);
    printf("Reserved free:         %" PRIu32 "\n", volume.root.reserved_free);
    printf("Anodes per block:      %" PRIu32 "\n", volume.anodes_per_block);
    printf("Indexes per block:     %" PRIu32 "\n", volume.indexes_per_block);
    printf("Root extension block:  %" PRIu32 "\n", volume.root.extension_block);
    printf("File size format limit: %" PRIu64 " bytes\n", pfs3_file_size_limit(&volume));
    printf("Large-file mode:       %s\n", volume.large_file ? "enabled" : "disabled");
    printf("Access mode:           read-only\n");

    pfs3_image_close(&image);
    return 0;
}

struct print_context {
    int count;
};

static int print_entry(const struct pfs3_dir_entry *entry, void *userdata)
{
    struct print_context *ctx = userdata;
    printf("%-9s %12" PRIu64 "  A=%-10" PRIu32 " P=%02x  %s",
           pfs3_type_name(entry->type), entry->size, entry->anode,
           entry->protection, entry->name);
    if (entry->comment[0]) printf("  ; %s", entry->comment);
    putchar('\n');
    ctx->count++;
    return 0;
}

static int command_ls(const char *image_path, const char *path,
                      const struct pfs3_open_options *options)
{
    struct pfs3_image image;
    struct pfs3_volume volume;
    struct pfs3_dir_entry target;
    struct pfs3_error error = {{0}};
    struct print_context ctx = {0};
    bool is_root;
    int rc = open_for_command(image_path, options, &image, &volume);
    if (rc) return rc;

    if (!pfs3_lookup_path(&volume, path, &target, &is_root, &error)) {
        fprintf(stderr, "error: %s\n", error.message);
        pfs3_image_close(&image);
        return 1;
    }
    if (!is_root && !pfs3_type_is_directory(target.type)) {
        print_entry(&target, &ctx);
        pfs3_image_close(&image);
        return 0;
    }
    if (!pfs3_list_directory(&volume,
                             is_root ? PFS3_ANODE_ROOTDIR : target.anode,
                             print_entry, &ctx, &error)) {
        fprintf(stderr, "error: %s\n", error.message);
        pfs3_image_close(&image);
        return 1;
    }
    printf("%d entr%s\n", ctx.count, ctx.count == 1 ? "y" : "ies");
    pfs3_image_close(&image);
    return 0;
}

struct tree_context {
    struct pfs3_volume *volume;
    struct pfs3_error *error;
    unsigned depth;
    unsigned max_depth;
    uint32_t visited[4096];
    size_t visited_count;
    bool failed;
};

static bool tree_seen(struct tree_context *ctx, uint32_t anode)
{
    size_t i;
    for (i = 0; i < ctx->visited_count; ++i) {
        if (ctx->visited[i] == anode) return true;
    }
    if (ctx->visited_count < sizeof(ctx->visited) / sizeof(ctx->visited[0])) {
        ctx->visited[ctx->visited_count++] = anode;
    }
    return false;
}

static int tree_entry(const struct pfs3_dir_entry *entry, void *userdata)
{
    struct tree_context *ctx = userdata;
    unsigned i;
    for (i = 0; i < ctx->depth; ++i) printf("  ");
    printf("%s%s", entry->name, pfs3_type_is_directory(entry->type) ? "/" : "");
    if (pfs3_type_is_file(entry->type)) printf(" (%" PRIu64 ")", entry->size);
    putchar('\n');

    if (pfs3_type_is_directory(entry->type) && ctx->depth < ctx->max_depth &&
        !tree_seen(ctx, entry->anode)) {
        ctx->depth++;
        if (!pfs3_list_directory(ctx->volume, entry->anode, tree_entry, ctx, ctx->error)) {
            ctx->failed = true;
            return -1;
        }
        ctx->depth--;
    }
    return 0;
}

static int command_tree(const char *image_path, const char *path,
                        const struct pfs3_open_options *options)
{
    struct pfs3_image image;
    struct pfs3_volume volume;
    struct pfs3_dir_entry target;
    struct pfs3_error error = {{0}};
    struct tree_context ctx;
    bool is_root;
    uint32_t start_anode;
    int rc = open_for_command(image_path, options, &image, &volume);
    if (rc) return rc;

    if (!pfs3_lookup_path(&volume, path, &target, &is_root, &error)) {
        fprintf(stderr, "error: %s\n", error.message);
        pfs3_image_close(&image);
        return 1;
    }
    if (!is_root && !pfs3_type_is_directory(target.type)) {
        printf("%s (%" PRIu64 ")\n", target.name, target.size);
        pfs3_image_close(&image);
        return 0;
    }
    start_anode = is_root ? PFS3_ANODE_ROOTDIR : target.anode;
    memset(&ctx, 0, sizeof(ctx));
    ctx.volume = &volume;
    ctx.error = &error;
    ctx.max_depth = 256;
    tree_seen(&ctx, start_anode);
    printf("%s/\n", is_root ? volume.root.volume_name : target.name);
    ctx.depth = 1;
    if (!pfs3_list_directory(&volume, start_anode, tree_entry, &ctx, &error) || ctx.failed) {
        fprintf(stderr, "error: %s\n", error.message);
        pfs3_image_close(&image);
        return 1;
    }
    pfs3_image_close(&image);
    return 0;
}


struct verify_context {
    struct pfs3_volume *volume;
    struct pfs3_error *error;
    uint32_t *directory_anodes;
    size_t directory_count;
    size_t directory_capacity;
    uint64_t files;
    uint64_t directories;
    uint64_t links;
    uint64_t other;
    uint64_t bytes;
    uint64_t entries;
    unsigned depth;
    bool failed;
};

static bool verify_directory_seen(struct verify_context *ctx, uint32_t anode)
{
    size_t i;
    uint32_t *grown;
    for (i = 0; i < ctx->directory_count; ++i) {
        if (ctx->directory_anodes[i] == anode) return true;
    }
    if (ctx->directory_count == ctx->directory_capacity) {
        size_t new_capacity = ctx->directory_capacity ? ctx->directory_capacity * 2u : 256u;
        if (new_capacity < ctx->directory_capacity ||
            new_capacity > SIZE_MAX / sizeof(*ctx->directory_anodes)) {
            snprintf(ctx->error->message, sizeof(ctx->error->message),
                     "too many directories while verifying");
            ctx->failed = true;
            return true;
        }
        grown = realloc(ctx->directory_anodes,
                        new_capacity * sizeof(*ctx->directory_anodes));
        if (!grown) {
            snprintf(ctx->error->message, sizeof(ctx->error->message),
                     "out of memory recording directory anodes");
            ctx->failed = true;
            return true;
        }
        ctx->directory_anodes = grown;
        ctx->directory_capacity = new_capacity;
    }
    ctx->directory_anodes[ctx->directory_count++] = anode;
    return false;
}

static int verify_entry(const struct pfs3_dir_entry *entry, void *userdata)
{
    struct verify_context *ctx = userdata;
    ctx->entries++;

    if (entry->name[0] == '\0') {
        snprintf(ctx->error->message, sizeof(ctx->error->message),
                 "directory entry has an empty name");
        ctx->failed = true;
        return -1;
    }

    if (pfs3_type_is_directory(entry->type)) {
        ctx->directories++;
        if (entry->type == 4) ctx->links++;
        if (ctx->depth >= 1024u) {
            snprintf(ctx->error->message, sizeof(ctx->error->message),
                     "directory nesting exceeds 1024 levels at '%s'", entry->name);
            ctx->failed = true;
            return -1;
        }
        if (verify_directory_seen(ctx, entry->anode)) {
            if (!ctx->failed) {
                snprintf(ctx->error->message, sizeof(ctx->error->message),
                         "directory cycle or duplicate directory anode %" PRIu32 " at '%s'",
                         entry->anode, entry->name);
                ctx->failed = true;
            }
            return -1;
        }
        ctx->depth++;
        if (!pfs3_list_directory(ctx->volume, entry->anode,
                                 verify_entry, ctx, ctx->error)) {
            ctx->failed = true;
            return -1;
        }
        ctx->depth--;
        return 0;
    }

    if (pfs3_type_is_file(entry->type)) {
        ctx->files++;
        if (entry->type == -4) ctx->links++;
        ctx->bytes += entry->size;
        if (!pfs3_validate_file(ctx->volume, entry, ctx->error)) {
            ctx->failed = true;
            return -1;
        }
        return 0;
    }

    ctx->other++;
    return 0;
}

static int command_verify(const char *image_path,
                          const struct pfs3_open_options *options)
{
    struct pfs3_image image;
    struct pfs3_volume volume;
    struct pfs3_error error = {{0}};
    struct verify_context ctx;
    int rc = open_for_command(image_path, options, &image, &volume);
    if (rc) return rc;

    memset(&ctx, 0, sizeof(ctx));
    ctx.volume = &volume;
    ctx.error = &error;
    ctx.directories = 1; /* root */
    if (verify_directory_seen(&ctx, PFS3_ANODE_ROOTDIR) ||
        !pfs3_list_directory(&volume, PFS3_ANODE_ROOTDIR,
                             verify_entry, &ctx, &error) || ctx.failed) {
        fprintf(stderr, "FAIL: %s\n", error.message[0] ? error.message : "verification failed");
        free(ctx.directory_anodes);
        pfs3_image_close(&image);
        return 1;
    }

    printf("PASS: read-only PFS3 traversal verification\n");
    printf("Volume:       %s\n", volume.root.volume_name);
    printf("Entries:      %" PRIu64 "\n", ctx.entries);
    printf("Directories:  %" PRIu64 "\n", ctx.directories);
    printf("Files:        %" PRIu64 "\n", ctx.files);
    printf("Links:        %" PRIu64 "\n", ctx.links);
    printf("Other:        %" PRIu64 "\n", ctx.other);
    printf("File bytes:   %" PRIu64 "\n", ctx.bytes);
    printf("Image access: read-only; no blocks were modified\n");

    free(ctx.directory_anodes);
    pfs3_image_close(&image);
    return 0;
}

static int command_extract(const char *image_path, const char *pfs_path,
                           const char *output_path,
                           const struct pfs3_open_options *options)
{
    struct pfs3_image image;
    struct pfs3_volume volume;
    struct pfs3_dir_entry target;
    struct pfs3_error error = {{0}};
    bool is_root;
    int rc = open_for_command(image_path, options, &image, &volume);
    if (rc) return rc;

    if (!pfs3_lookup_path(&volume, pfs_path, &target, &is_root, &error)) {
        fprintf(stderr, "error: %s\n", error.message);
        pfs3_image_close(&image);
        return 1;
    }
    if (is_root || !pfs3_type_is_file(target.type)) {
        fprintf(stderr, "error: '%s' is not a regular file\n", pfs_path);
        pfs3_image_close(&image);
        return 1;
    }
    if (!pfs3_extract_file(&volume, &target, output_path, &error)) {
        fprintf(stderr, "error: %s\n", error.message);
        pfs3_image_close(&image);
        return 1;
    }
    printf("Extracted %s (%" PRIu64 " bytes) to %s\n", target.name, target.size, output_path);
    pfs3_image_close(&image);
    return 0;
}

int main(int argc, char **argv)
{
    const char *command;
    struct cli_args args;

    if (argc < 2 || strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
        usage(argc < 2 ? stderr : stdout);
        return argc < 2 ? 2 : 0;
    }
    command = argv[1];
    if (!parse_command_args(argc, argv, 2, &args)) {
        usage(stderr);
        return 2;
    }

    if (strcmp(command, "partitions") == 0) {
        if (args.positional_count != 1) {
            usage(stderr);
            return 2;
        }
        return command_partitions(args.positionals[0]);
    }
    if (strcmp(command, "info") == 0) {
        if (args.positional_count != 1) {
            usage(stderr);
            return 2;
        }
        return command_info(args.positionals[0], &args.open);
    }
    if (strcmp(command, "ls") == 0) {
        if (args.positional_count < 1 || args.positional_count > 2) {
            usage(stderr);
            return 2;
        }
        return command_ls(args.positionals[0],
                          args.positional_count == 2 ? args.positionals[1] : "/",
                          &args.open);
    }
    if (strcmp(command, "tree") == 0) {
        if (args.positional_count < 1 || args.positional_count > 2) {
            usage(stderr);
            return 2;
        }
        return command_tree(args.positionals[0],
                            args.positional_count == 2 ? args.positionals[1] : "/",
                            &args.open);
    }
    if (strcmp(command, "verify") == 0) {
        if (args.positional_count != 1) {
            usage(stderr);
            return 2;
        }
        return command_verify(args.positionals[0], &args.open);
    }
    if (strcmp(command, "extract") == 0) {
        if (args.positional_count != 3) {
            usage(stderr);
            return 2;
        }
        return command_extract(args.positionals[0], args.positionals[1],
                               args.positionals[2], &args.open);
    }

    fprintf(stderr, "unknown command: %s\n", command);
    usage(stderr);
    return 2;
}
