#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#define PFS3_FULLTEST_NO_MAIN 1
#include "fulltest.c"

#include <dirent.h>
#include <fcntl.h>
#include <libgen.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/types.h>

#define COPY_BUFFER (1024u * 1024u)

struct beta_cli {
    const char *command;
    const char *image;
    const char *arg1;
    const char *arg2;
    struct pfs3_open_options options;
};

static void beta_usage(void)
{
    puts("pfs3beta 0.12.0 - transactional real-HDF write beta\n\n"
         "Usage:\n"
         "  pfs3beta verify IMAGE [--raw|--partition N|--partition-name NAME]\n"
         "  pfs3beta put IMAGE HOSTFILE NAME [options]\n"
         "  pfs3beta delete IMAGE NAME [options]\n"
         "  pfs3beta rename IMAGE OLDNAME NEWNAME [options]\n\n"
         "Mutation commands work on a same-directory temporary copy, run a full\n"
         "traversal/bitmap verification, create a timestamped backup, then use an\n"
         "atomic rename. Only root-directory objects are supported in this beta.\n"
         "Never run while Amiberry or another program has the HDF open writable.");
}

static bool parse_options(int argc, char **argv, int start,
                          struct pfs3_open_options *options)
{
    for (int i = start; i < argc; ++i) {
        if (!strcmp(argv[i], "--raw")) options->raw = true;
        else if (!strcmp(argv[i], "--partition") && i + 1 < argc) {
            options->partition_set = true;
            options->partition_index = (unsigned)strtoul(argv[++i], NULL, 0);
        } else if (!strcmp(argv[i], "--partition-name") && i + 1 < argc) {
            options->partition_name_set = true;
            snprintf(options->partition_name, sizeof(options->partition_name),
                     "%s", argv[++i]);
        } else {
            fprintf(stderr, "unknown option: %s\n", argv[i]);
            return false;
        }
    }
    return true;
}

static bool root_name_safe(const char *name)
{
    size_t length;
    if (!name || !*name || strchr(name, '/') || strchr(name, ':')) return false;
    length = strlen(name);
    return length <= PFS3_MAX_NAME && strcmp(name, ".") && strcmp(name, "..");
}

static bool beta_profile_supported(const struct pfs3_volume *volume,
                                   struct pfs3_error *error)
{
    /* The real-volume writer has only been audited and exercised against the
     * common 512-byte filesystem / 1024-byte reserved-block layout. Refuse
     * variants whose reserved bitmap or large-file rules differ. */
    if (volume->fs_block_size != 512u ||
        volume->reserved_block_size != 1024u ||
        volume->root.root_cluster_blocks < 2u) {
        full_error(error,
                   "write beta supports only 512-byte blocks, 1024-byte reserved blocks and root clusters of at least two blocks");
        return false;
    }
    if (volume->root.options & PFS3_MODE_INDEXING) {
        full_error(error, "write beta refuses indexed directory volumes");
        return false;
    }
    if (volume->large_file) {
        full_error(error, "write beta does not yet support the PFS3 large-file option");
        return false;
    }
    return true;
}

static void beta_crash_point(const char *point)
{
    const char *requested = getenv("PFS3_BETA_CRASH_POINT");
    if (requested && strcmp(requested, point) == 0) {
        fprintf(stderr, "TEST CRASH POINT: %s\n", point);
        fflush(NULL);
        (void)kill(getpid(), SIGKILL);
        _exit(137);
    }
}

static bool join_path2(char output[PATH_MAX], const char *left,
                       const char *right, struct pfs3_error *error)
{
    size_t a = strlen(left), b = strlen(right);
    if (a + 1u + b + 1u > PATH_MAX) {
        full_error(error, "transaction path is too long");
        return false;
    }
    memcpy(output, left, a);
    output[a] = '/';
    memcpy(output + a + 1u, right, b + 1u);
    return true;
}

static bool copy_fd_all(int source, int destination, struct pfs3_error *error)
{
    uint8_t *buffer = malloc(COPY_BUFFER);
    if (!buffer) {
        full_error(error, "out of memory copying image");
        return false;
    }
    if (lseek(source, 0, SEEK_SET) < 0 || lseek(destination, 0, SEEK_SET) < 0 ||
        ftruncate(destination, 0) != 0) {
        snprintf(error->message, sizeof(error->message),
                 "cannot prepare image copy: %s", strerror(errno));
        free(buffer);
        return false;
    }
    for (;;) {
        ssize_t got = read(source, buffer, COPY_BUFFER);
        if (got < 0) {
            if (errno == EINTR) continue;
            snprintf(error->message, sizeof(error->message),
                     "image read failed: %s", strerror(errno));
            free(buffer);
            return false;
        }
        if (got == 0) break;
        size_t done = 0u;
        while (done < (size_t)got) {
            ssize_t wrote = write(destination, buffer + done, (size_t)got - done);
            if (wrote < 0) {
                if (errno == EINTR) continue;
                snprintf(error->message, sizeof(error->message),
                         "image copy write failed: %s", strerror(errno));
                free(buffer);
                return false;
            }
            done += (size_t)wrote;
        }
    }
    free(buffer);
    return fsync(destination) == 0;
}

static bool fsync_directory(const char *path)
{
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    bool ok;
    if (fd < 0) return false;
    ok = fsync(fd) == 0;
    close(fd);
    return ok;
}

static bool split_image_path(const char *path, char directory[PATH_MAX],
                             char base[NAME_MAX + 1u])
{
    char a[PATH_MAX], b[PATH_MAX];
    if (strlen(path) >= sizeof(a)) return false;
    snprintf(a, sizeof(a), "%s", path);
    snprintf(b, sizeof(b), "%s", path);
    snprintf(directory, PATH_MAX, "%s", dirname(a));
    snprintf(base, NAME_MAX + 1u, "%s", basename(b));
    return *base != '\0';
}

static bool write_host_chain(struct pfs3_volume *volume,
                             const struct real_chain *chain,
                             FILE *source, uint64_t size,
                             struct pfs3_error *error)
{
    uint8_t *block = calloc(volume->fs_block_size, 1u);
    uint64_t done = 0u;
    if (!block) {
        full_error(error, "out of memory importing host file");
        return false;
    }
    if (fseeko(source, 0, SEEK_SET) != 0) {
        snprintf(error->message, sizeof(error->message),
                 "cannot rewind host file: %s", strerror(errno));
        free(block);
        return false;
    }
    for (size_t item = 0u; item < chain->count && done < size; ++item) {
        for (uint32_t offset = 0u;
             offset < chain->items[item].count && done < size; ++offset) {
            size_t take = (size - done < volume->fs_block_size)
                        ? (size_t)(size - done) : volume->fs_block_size;
            memset(block, 0, volume->fs_block_size);
            if (fread(block, 1u, take, source) != take) {
                snprintf(error->message, sizeof(error->message),
                         "short read from host file");
                free(block);
                return false;
            }
            if (!fs_io(volume, chain->items[item].start + offset,
                       block, true, error)) {
                free(block);
                return false;
            }
            done += take;
        }
    }
    free(block);
    if (done != size) {
        full_error(error, "host import length mismatch");
        return false;
    }
    return true;
}

static bool beta_put(struct pfs3_volume *volume, const char *host_path,
                     const char *name, struct pfs3_error *error)
{
    struct stat st;
    FILE *source = NULL;
    struct raw_entry entry;
    bool found;
    uint64_t size;
    uint32_t blocks;
    struct real_chain old_chain = {0}, new_chain = {0};
    bool existing = false, committed = false;
    uint32_t head = 0u;

    if (!root_name_safe(name)) {
        full_error(error, "beta put requires a valid root filename");
        return false;
    }
    if (lstat(host_path, &st) != 0 || !S_ISREG(st.st_mode) || S_ISLNK(st.st_mode)) {
        full_error(error, "HOSTFILE must be a regular non-symlink file");
        return false;
    }
    if (st.st_size < 0 || (uint64_t)st.st_size > UINT32_MAX) {
        full_error(error, "beta put currently supports files up to 4 GiB minus one byte");
        return false;
    }
    size = (uint64_t)st.st_size;
    blocks = (uint32_t)((size + volume->fs_block_size - 1u) /
                        volume->fs_block_size);
    source = fopen(host_path, "rb");
    if (!source) {
        snprintf(error->message, sizeof(error->message),
                 "cannot open host file: %s", strerror(errno));
        return false;
    }
    if (!find_root_entry(volume, name, &entry, &found, error)) goto fail;
    existing = found;
    if (existing) {
        if (entry.type != ST_FILE || !load_chain(volume, entry.anode, &old_chain, error)) goto fail;
        head = entry.anode;
    } else if (!reserve_anode(volume, &head, error)) goto fail;

    if (!allocate_fragmented_chain(volume, head, blocks, &new_chain, error) ||
        !write_host_chain(volume, &new_chain, source, size, error) ||
        !commit_chain(volume, &new_chain, error)) goto fail;
    committed = true;

    if (existing) {
        int64_t delta;
        if (!update_entry_size(volume, &entry, size, error) ||
            !release_chain_allocation(volume, &old_chain, false, false, error)) goto fail;
        delta = (int64_t)old_chain.total_blocks - (int64_t)new_chain.total_blocks;
        if (delta != 0 && !update_root_counts(volume, delta, error)) goto fail;
    } else {
        if (blocks != 0u && !update_root_counts(volume, -(int64_t)blocks, error)) goto fail;
        if (!append_root_entry(volume, name, head, size, 0u,
                               "Imported by libpfs3 0.7 beta", error)) goto fail;
    }
    fclose(source);
    chain_reset(&old_chain);
    chain_reset(&new_chain);
    return true;

fail:
    {
        struct pfs3_error ignored = {{0}};
        if (existing && committed) (void)commit_chain(volume, &old_chain, &ignored);
        (void)release_chain_allocation(volume, &new_chain, false, false, &ignored);
        if (!existing && head != 0u) (void)set_anode(volume, head, 0u, 0u, 0u, &ignored);
    }
    if (source) fclose(source);
    chain_reset(&old_chain);
    chain_reset(&new_chain);
    return false;
}

static bool beta_rename(struct pfs3_volume *volume, const char *old_name,
                        const char *new_name, struct pfs3_error *error)
{
    struct raw_entry old_entry, existing;
    struct pfs3_dir_entry metadata;
    bool old_found, new_found, root;
    if (!root_name_safe(old_name) || !root_name_safe(new_name)) {
        full_error(error, "beta rename supports root filenames only");
        return false;
    }
    if (!find_root_entry(volume, old_name, &old_entry, &old_found, error) || !old_found) {
        full_error(error, "rename source not found");
        return false;
    }
    if (!find_root_entry(volume, new_name, &existing, &new_found, error)) return false;
    if (new_found) {
        full_error(error, "rename destination already exists");
        return false;
    }
    if (!pfs3_lookup_path(volume, old_name, &metadata, &root, error) || root) return false;
    if (!append_root_entry_at(volume, new_name, old_entry.anode, old_entry.size,
                              old_entry.protection, metadata.comment,
                              metadata.creation_day, metadata.creation_minute,
                              metadata.creation_tick, error)) return false;
    if (!remove_entry(volume, &old_entry, error) ||
        !prune_empty_root_dirblock(volume, old_entry.directory_block, error)) return false;
    return true;
}

static bool beta_mutate_copy(const struct beta_cli *cli, const char *path,
                             struct pfs3_error *error)
{
    struct pfs3_image image;
    struct pfs3_volume volume;
    struct verify_ctx summary;
    bool ok = false;
    memset(&image, 0, sizeof(image));
    memset(&volume, 0, sizeof(volume));
    if (!pfs3_image_open_rw(&image, path, error) ||
        !pfs3_volume_open(&volume, &image, &cli->options, error)) return false;
    if (!beta_profile_supported(&volume, error)) goto out;
    /* A completely full volume must still permit delete, and a rename may fit
     * in an existing directory block without allocating data.  Only reject a
     * put up front; the lower allocation routines remain the final authority. */
    if (!strcmp(cli->command, "put") &&
        volume.root.blocks_free <= volume.root.always_free) {
        full_error(error, "volume has no allocatable space above always-free reserve");
        goto out;
    }
    if (!strcmp(cli->command, "put")) ok = beta_put(&volume, cli->arg1, cli->arg2, error);
    else if (!strcmp(cli->command, "delete")) ok = delete_file_full(&volume, cli->arg1, error);
    else if (!strcmp(cli->command, "rename")) ok = beta_rename(&volume, cli->arg1, cli->arg2, error);
    if (!ok) goto out;
    if (!sync_image(&image) || !full_audit(&volume, true, error, &summary)) {
        if (!error->message[0]) full_error(error, "post-write verification failed");
        ok = false;
        goto out;
    }
    printf("VERIFY PASS: files=%" PRIu64 " dirs=%" PRIu64
           " bytes=%" PRIu64 " free=%" PRIu32 "\n",
           summary.files, summary.dirs, summary.bytes, volume.root.blocks_free);
out:
    pfs3_image_close(&image);
    return ok;
}

static bool transactional_mutation(const struct beta_cli *cli,
                                   struct pfs3_error *error)
{
    char directory[PATH_MAX], base[NAME_MAX + 1u];
    char temp_template[PATH_MAX], backup_dir[PATH_MAX], backup_path[PATH_MAX];
    struct stat st;
    int source = -1, temp = -1, backup = -1;
    bool renamed = false;
    time_t now = time(NULL);

    if (!split_image_path(cli->image, directory, base)) {
        full_error(error, "image path is too long");
        return false;
    }
    source = open(cli->image, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (source < 0 || fstat(source, &st) != 0 || !S_ISREG(st.st_mode)) {
        snprintf(error->message, sizeof(error->message),
                 "cannot open regular image: %s", strerror(errno));
        goto fail;
    }
    if (flock(source, LOCK_EX | LOCK_NB) != 0) {
        full_error(error, "image is locked by another cooperating writer");
        goto fail;
    }
    {
        char temp_leaf[NAME_MAX + 64u];
        int written = snprintf(temp_leaf, sizeof(temp_leaf),
                               ".%s.libpfs3-txn-XXXXXX", base);
        if (written < 0 || (size_t)written >= sizeof(temp_leaf) ||
            !join_path2(temp_template, directory, temp_leaf, error)) goto fail;
    }
    temp = mkstemp(temp_template);
    if (temp < 0 || fchmod(temp, st.st_mode & 0777) != 0 ||
        !copy_fd_all(source, temp, error)) goto fail;
    close(temp); temp = -1;
    beta_crash_point("after-copy");

    if (!beta_mutate_copy(cli, temp_template, error)) goto fail;
    beta_crash_point("after-verify");

    if (!join_path2(backup_dir, directory, ".libpfs3-backups", error)) goto fail;
    if (mkdir(backup_dir, 0700) != 0 && errno != EEXIST) {
        snprintf(error->message, sizeof(error->message),
                 "cannot create backup directory: %s", strerror(errno));
        goto fail;
    }
    {
        char backup_leaf[NAME_MAX + 96u];
        int written = snprintf(backup_leaf, sizeof(backup_leaf),
                               "%s.%lld.%ld.bak", base,
                               (long long)now, (long)getpid());
        if (written < 0 || (size_t)written >= sizeof(backup_leaf) ||
            !join_path2(backup_path, backup_dir, backup_leaf, error)) goto fail;
    }
    backup = open(backup_path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (backup < 0 || !copy_fd_all(source, backup, error)) goto fail;
    close(backup); backup = -1;
    if (!fsync_directory(backup_dir)) {
        full_error(error, "backup created but backup-directory fsync failed");
        goto fail;
    }
    beta_crash_point("after-backup");

    if (rename(temp_template, cli->image) != 0) {
        snprintf(error->message, sizeof(error->message),
                 "atomic image replacement failed: %s", strerror(errno));
        goto fail;
    }
    renamed = true;
    beta_crash_point("after-rename");
    if (!fsync_directory(directory)) {
        fprintf(stderr,
                "WARNING: image replacement succeeded, but parent-directory fsync failed; backup is %s\n",
                backup_path);
    }
    printf("COMMIT PASS: %s\nBackup: %s\n", cli->image, backup_path);
    close(source);
    return true;

fail:
    if (backup >= 0) close(backup);
    if (temp >= 0) close(temp);
    if (!renamed) unlink(temp_template);
    if (source >= 0) close(source);
    return false;
}

static int beta_verify(const struct beta_cli *cli)
{
    struct pfs3_image image;
    struct pfs3_volume volume;
    struct pfs3_error error = {{0}};
    struct verify_ctx summary;
    if (!pfs3_image_open(&image, cli->image, &error) ||
        !pfs3_volume_open(&volume, &image, &cli->options, &error) ||
        !full_audit(&volume, true, &error, &summary)) {
        fprintf(stderr, "VERIFY FAILED: %s\n", error.message);
        pfs3_image_close(&image);
        return 1;
    }
    printf("VERIFY PASS: files=%" PRIu64 " dirs=%" PRIu64
           " bytes=%" PRIu64 " free=%" PRIu32 "\n",
           summary.files, summary.dirs, summary.bytes, volume.root.blocks_free);
    pfs3_image_close(&image);
    return 0;
}

int main(int argc, char **argv)
{
    struct beta_cli cli;
    struct pfs3_error error = {{0}};
    int option_start;
    memset(&cli, 0, sizeof(cli));
    if (argc < 3) { beta_usage(); return 2; }
    cli.command = argv[1];
    cli.image = argv[2];
    if (!strcmp(cli.command, "verify")) option_start = 3;
    else if (!strcmp(cli.command, "delete")) {
        if (argc < 4) { beta_usage(); return 2; }
        cli.arg1 = argv[3]; option_start = 4;
    } else if (!strcmp(cli.command, "put") || !strcmp(cli.command, "rename")) {
        if (argc < 5) { beta_usage(); return 2; }
        cli.arg1 = argv[3]; cli.arg2 = argv[4]; option_start = 5;
    } else { beta_usage(); return 2; }
    if (!parse_options(argc, argv, option_start, &cli.options)) return 2;
    if (!strcmp(cli.command, "verify")) return beta_verify(&cli);
    if (!transactional_mutation(&cli, &error)) {
        fprintf(stderr, "TRANSACTION ABORTED: %s\nOriginal image was not replaced.\n",
                error.message[0] ? error.message : "unknown error");
        return 1;
    }
    return 0;
}
