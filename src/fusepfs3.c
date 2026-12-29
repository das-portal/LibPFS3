#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L
#define FUSE_USE_VERSION 35

#include <fuse3/fuse.h>

#include "pfs3.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

struct fusepfs3 {
    struct pfs3_image image;
    struct pfs3_volume volume;
    struct pfs3_open_options options;
    char image_path[PATH_MAX];
    char backup_path[PATH_MAX];
    bool read_only;
    struct file_node *files;
    uid_t uid;
    gid_t gid;
    pthread_mutex_t mutex;
};

/* One coherent object per live anode, shared by ALL open descriptors. */
struct file_node {
    struct file_node *next;
    struct pfs3_dir_entry entry;
    char path[PFS3_MAX_PATH];
    FILE *detached;
    uint64_t size;
    size_t refs;
    bool linked;
};
struct open_file {
    struct file_node *node;
    int flags;
};

static struct fusepfs3 *fs_state(void)
{
    return fuse_get_context()->private_data;
}

static int pfs_error(const struct pfs3_error *error)
{
    const char *message = error != NULL ? error->message : "";
    if (strstr(message, "recovery") || strstr(message, "outcome uncertain")) return -EIO;
    if (strstr(message, "out of memory") || strstr(message, "memory limit")) return -ENOMEM;
    if (strstr(message, "descendant")) return -EINVAL;
    if (strstr(message, "unsupported")) return -EOPNOTSUPP;
    if (strstr(message, "not found") || strstr(message, "was not found")) return -ENOENT;
    if (strstr(message, "already exists")) return -EEXIST;
    if (strstr(message, "not empty")) return -ENOTEMPTY;
    if (strstr(message, "not a directory")) return -ENOTDIR;
    if (strstr(message, "is a directory")) return -EISDIR;
    if (strstr(message, "no free") || strstr(message, "full") ||
        strstr(message, "allocation") || strstr(message, "not enough allocatable") ||
        strstr(message, "always-free reserve")) return -ENOSPC;
    if (strstr(message, "file size limit") || strstr(message, "file too large") ||
        strstr(message, "file size exceeds")) return -EFBIG;
    if (strstr(message, "too long")) return -ENAMETOOLONG;
    if (strstr(message, "read-only") || strstr(message, "writable")) return -EROFS;
    if (strstr(message, "out of memory")) return -ENOMEM;
    return -EIO;
}

static mode_t entry_mode(const struct pfs3_dir_entry *entry, bool root)
{
    mode_t mode = (root || pfs3_type_is_directory(entry->type)) ? S_IFDIR : S_IFREG;
    uint8_t protection = entry->protection;
    if ((protection & 0x08u) == 0u) mode |= 0444;
    if ((protection & 0x04u) == 0u && (protection & 0x01u) == 0u) mode |= 0222;
    if (root || pfs3_type_is_directory(entry->type) || (protection & 0x02u) == 0u)
        mode |= 0111;
    return mode;
}

static time_t amiga_time(const struct pfs3_dir_entry *entry)
{
    /* AmigaDOS epoch: 1978-01-01. Ticks are 1/50 second. */
    const int64_t unix_to_amiga = 252460800LL;
    int64_t value = unix_to_amiga + (int64_t)entry->creation_day * 86400LL +
                    (int64_t)entry->creation_minute * 60LL +
                    (int64_t)entry->creation_tick / 50LL;
    return (time_t)value;
}

/* FUSE supplies Linux paths, never Amiga volume qualifiers. Handle-only
 * callbacks can legitimately have no path (nullpath_ok). */
static bool invalid_linux_path(const char *path)
{
    return path && (path[0] != '/' || strchr(path, ':') != NULL);
}

static int lookup_locked(struct fusepfs3 *fs, const char *path,
                         struct pfs3_dir_entry *entry, bool *is_root)
{
    if (invalid_linux_path(path)) return -EINVAL;
    struct pfs3_error error = {{0}};
    if (!path) return -ENOENT;
    if (fs->image.poisoned) return -EIO;
    if (!pfs3_lookup_path(&fs->volume, path, entry, is_root, &error))
        return pfs_error(&error);
    return 0;
}


static struct open_file *handle_of(const struct fuse_file_info *fi)
{
    return fi ? (struct open_file *)(uintptr_t)fi->fh : NULL;
}
static struct file_node *find_node(struct fusepfs3 *fs, uint32_t anode)
{
    for (struct file_node *n = fs->files; n; n = n->next)
        if (n->linked && n->entry.anode == anode) return n;
    return NULL;
}
static void drop_node(struct fusepfs3 *fs, struct file_node *n)
{
    struct file_node **link = &fs->files;
    while (*link && *link != n) link = &(*link)->next;
    if (*link) *link = n->next;
    if (n->detached) fclose(n->detached);
    free(n);
}
static int node_for_path(struct fusepfs3 *fs, const char *path, struct file_node **out)
{
    struct pfs3_dir_entry entry;
    struct file_node *n;
    bool root = false;
    int rc = lookup_locked(fs, path, &entry, &root);
    if (rc) return rc;
    if (root || pfs3_type_is_directory(entry.type)) return -EISDIR;
    if (entry.type != -3) return -EOPNOTSUPP;
    n = find_node(fs, entry.anode);
    if (n) { *out = n; return 0; }
    /* Large values are never narrowed to size_t; the kernel supplies
     * 64-bit offsets on both amd64 and arm64. */
    if (entry.size > (uint64_t)INT64_MAX) return -EFBIG;
    n = calloc(1, sizeof(*n));
    if (!n) return -ENOMEM;
    if (!path || snprintf(n->path, sizeof(n->path), "%s", path) >= (int)sizeof(n->path)) {
        free(n); return -ENAMETOOLONG;
    }
    n->size = entry.size;
    n->entry = entry; n->linked = true;
    n->next = fs->files; fs->files = n;
    *out = n;
    return 0;
}
static void fill_stat(struct fusepfs3 *fs, const struct pfs3_dir_entry *entry,
                       bool root, bool linked, struct stat *st)
{
    memset(st, 0, sizeof(*st));
    st->st_mode = entry_mode(entry, root);
    if (fs->read_only) st->st_mode &= ~(mode_t)0222;
    st->st_nlink = !linked ? 0 : (root || pfs3_type_is_directory(entry->type) ? 2 : 1);
    st->st_size = (off_t)entry->size;
    st->st_blksize = (blksize_t)fs->volume.fs_block_size;
    st->st_blocks = (blkcnt_t)((entry->size + 511u) / 512u);
    st->st_uid = fs->uid; st->st_gid = fs->gid;
    st->st_mtime = st->st_ctime = st->st_atime = root ? time(NULL) : amiga_time(entry);
}
static int fs_getattr(const char *path, struct stat *st, struct fuse_file_info *fi)
{
    struct fusepfs3 *fs = fs_state();
    struct open_file *h = handle_of(fi);
    struct pfs3_dir_entry entry;
    bool root = false;
    int rc = 0;
    pthread_mutex_lock(&fs->mutex);
    if (fs->image.poisoned) rc = -EIO;
    else if (h) {
        if (h->node->linked) {
            rc = lookup_locked(fs, h->node->path, &entry, &root);
            if (!rc) h->node->entry = entry;
        } else entry = h->node->entry;
        if (!rc) { entry.size = h->node->size; fill_stat(fs, &entry, false, h->node->linked, st); }
    } else {
        rc = lookup_locked(fs, path, &entry, &root);
        if (!rc) fill_stat(fs, &entry, root, true, st);
    }
    pthread_mutex_unlock(&fs->mutex);
    return rc;
}
/* nullpath_ok also suppresses the readdir pathname. Retain a private
 * directory handle and revalidate the name and anode before listing it. */
static int fs_opendir(const char *path, struct fuse_file_info *fi)
{
    struct fusepfs3 *fs = fs_state();
    struct open_file *h = calloc(1, sizeof(*h));
    bool root = false;
    if (!h) return -ENOMEM;
    h->node = calloc(1, sizeof(*h->node));
    if (!h->node) { free(h); return -ENOMEM; }
    pthread_mutex_lock(&fs->mutex);
    int rc = lookup_locked(fs, path, &h->node->entry, &root);
    if (!rc && !root && !pfs3_type_is_directory(h->node->entry.type))
        rc = -ENOTDIR;
    if (!rc && strlen(path) >= sizeof(h->node->path)) rc = -ENAMETOOLONG;
    if (!rc) {
        strcpy(h->node->path, path);
        h->node->linked = true;
        fi->fh = (uint64_t)(uintptr_t)h;
    } else {
        free(h->node);
        free(h);
    }
    pthread_mutex_unlock(&fs->mutex);
    return rc;
}

static int fs_releasedir(const char *path, struct fuse_file_info *fi)
{
    struct open_file *h = handle_of(fi);
    (void)path;
    if (h) {
        free(h->node);
        free(h);
        fi->fh = 0;
    }
    return 0;
}
struct readdir_context {
    void *buffer;
    fuse_fill_dir_t filler;
};
static int add_directory_entry(const struct pfs3_dir_entry *entry, void *userdata)
{
    struct readdir_context *ctx = userdata;
    struct stat st;
    memset(&st, 0, sizeof(st));
    st.st_mode = entry_mode(entry, false); st.st_size = (off_t)entry->size;
    return ctx->filler(ctx->buffer, entry->name, &st, 0, 0) != 0 ? 1 : 0;
}
static int fs_readdir(const char *path, void *buffer, fuse_fill_dir_t filler,
                      off_t offset, struct fuse_file_info *fi, enum fuse_readdir_flags flags)
{
    struct fusepfs3 *fs = fs_state();
    struct pfs3_dir_entry entry;
    struct pfs3_error error = {{0}};
    struct readdir_context context = { buffer, filler };
    bool root = false;
    int rc;
    struct open_file *dir = handle_of(fi);
    (void)offset; (void)flags;
    pthread_mutex_lock(&fs->mutex);
    rc = lookup_locked(fs, path ? path : (dir ? dir->node->path : NULL), &entry, &root);
    if (!rc && dir && dir->node->entry.anode != entry.anode) rc = -ESTALE;
    if (!rc && !root && !pfs3_type_is_directory(entry.type)) rc = -ENOTDIR;
    if (!rc) {
        filler(buffer, ".", NULL, 0, 0); filler(buffer, "..", NULL, 0, 0);
        if (!pfs3_list_directory(&fs->volume, root ? PFS3_ANODE_ROOTDIR : entry.anode,
                                 add_directory_entry, &context, &error)) rc = pfs_error(&error);
    }
    pthread_mutex_unlock(&fs->mutex); return rc;
}
/* Keep unlinked descriptors alive in private temporary storage. Prepare
 * before namespace mutation so a failed copy cannot destroy the original. */
static int preserve(struct fusepfs3 *fs, struct file_node *n)
{
    if (!n) return 0;
    struct pfs3_error e = {{0}};
    char buf[65536];
    FILE *f = tmpfile();
    if (!f) return -errno;
    for (uint64_t off=0; off<n->size;) {
        size_t len = n->size-off < sizeof buf ? (size_t)(n->size-off) : sizeof buf;
        if (!pfs3_read_range(&fs->volume,n->path,off,buf,len,&e) ||
            fwrite(buf,1,len,f)!=len) { fclose(f); return -EIO; }
        off += len;
    }
    if (fflush(f)) { fclose(f); return -EIO; }
    n->detached = f;
    return 0;
}

static void finish_detach(struct file_node *n, int rc)
{
    if (!n || !n->detached) return;
    if (rc) { fclose(n->detached); n->detached=NULL; }
    else n->linked=false;
}

static void refresh_node(struct fusepfs3 *fs, struct file_node *n, uint64_t size)
{
    n->size=size;
    n->entry.size=size;
    bool root=false;
    struct pfs3_dir_entry fresh;
    if (n->linked && !lookup_locked(fs,n->path,&fresh,&root)) n->entry=fresh;
}

static int resize_node(struct fusepfs3 *fs, struct file_node *n, uint64_t size)
{
    struct pfs3_error e = {{0}};
    if (size==n->size) return 0;
    if (n->linked) {
        if (!pfs3_truncate_file(&fs->volume,n->path,size,&e)) return pfs_error(&e);
    } else if (ftruncate(fileno(n->detached),(off_t)size)) return -errno;
    refresh_node(fs,n,size);
    return 0;
}
static int open_locked(struct fusepfs3 *fs, const char *path, struct fuse_file_info *fi)
{
    struct open_file *h;
    struct file_node *n;
    int rc;
    if (fs->read_only && (fi->flags & O_ACCMODE) != O_RDONLY) return -EROFS;
    h = calloc(1, sizeof(*h));
    if (!h) return -ENOMEM;
    rc = node_for_path(fs, path, &n);
    if (rc) { free(h); return rc; }
    if ((fi->flags & O_TRUNC) && (fi->flags & O_ACCMODE) != O_RDONLY)
        rc = resize_node(fs, n, 0);
    if (rc) { if (!n->refs) drop_node(fs, n); free(h); return rc; }
    h->node = n; h->flags = fi->flags; ++n->refs;
    fi->fh = (uint64_t)(uintptr_t)h;
    fi->direct_io = 1; fi->keep_cache = 0;
    return 0;
}
static int fs_open(const char *path, struct fuse_file_info *fi)
{
    struct fusepfs3 *fs = fs_state();
    int rc;
    pthread_mutex_lock(&fs->mutex);
    rc = fs->image.poisoned ? -EIO : open_locked(fs, path, fi);
    pthread_mutex_unlock(&fs->mutex); return rc;
}
static int fs_create(const char *path, mode_t mode, struct fuse_file_info *fi)
{
    struct fusepfs3 *fs = fs_state();
    struct pfs3_error error = {{0}};
    struct pfs3_dir_entry entry;
    bool root = false;
    int rc;
    (void)mode;
    if (fs->read_only) return -EROFS;
    pthread_mutex_lock(&fs->mutex);
    rc = lookup_locked(fs, path, &entry, &root);
    if (!rc && (fi->flags & O_EXCL)) rc = -EEXIST;
    else if (rc == -ENOENT) {
        rc = pfs3_write_file(&fs->volume, path, NULL, 0, false, &error) ? 0 : pfs_error(&error);
    }
    if (!rc) rc = open_locked(fs, path, fi);
    pthread_mutex_unlock(&fs->mutex); return rc;
}
static int fs_read(const char *path, char *buffer, size_t size, off_t offset,
                   struct fuse_file_info *fi)
{
    struct fusepfs3 *fs = fs_state();
    struct open_file *h = handle_of(fi);
    int rc;
    (void)path;
    if (!h || offset < 0 || (h->flags & O_ACCMODE) == O_WRONLY) return -EBADF;
    pthread_mutex_lock(&fs->mutex);
    if (fs->image.poisoned) rc = -EIO;
    else if ((uint64_t)offset >= h->node->size) rc = 0;
    else {
        if ((uint64_t)size > h->node->size - (uint64_t)offset) size = (size_t)(h->node->size - (uint64_t)offset);
        if (size > (size_t)INT_MAX) size = (size_t)INT_MAX;
        struct pfs3_error e = {{0}};
        if (h->node->linked)
            rc = pfs3_read_range(&fs->volume,h->node->path,(uint64_t)offset,buffer,size,&e)
                 ? (int)size : pfs_error(&e);
        else {
            ssize_t got=pread(fileno(h->node->detached),buffer,size,offset);
            rc=got<0 ? -errno : (int)got;
        }
    }
    pthread_mutex_unlock(&fs->mutex); return rc;
}
static int fs_write(const char *path, const char *buffer, size_t size, off_t offset,
                    struct fuse_file_info *fi)
{
    struct fusepfs3 *fs = fs_state();
    struct open_file *h = handle_of(fi);
    struct file_node *n;
    struct pfs3_error e = {{0}};
    int rc = 0;
    (void)path;
    if (fs->read_only) return -EROFS;
    if (!h || offset < 0 || (h->flags & O_ACCMODE) == O_RDONLY) return -EBADF;
    if (size > INT_MAX) return -EFBIG;
    pthread_mutex_lock(&fs->mutex);
    n = h->node;
    if (fs->image.poisoned) { rc = -EIO; goto done; }
    if (!size) goto done; /* A zero-byte write MUST NOT extend the file. */
    if (h->flags & O_APPEND) offset = (off_t)n->size;
    uint64_t limit = pfs3_file_size_limit(&fs->volume);
    if ((uint64_t)offset > limit || (uint64_t)size > limit - (uint64_t)offset) {
        rc = -EFBIG; goto done;
    }
    if (n->linked) {
        if (!pfs3_write_range(&fs->volume,n->path,(uint64_t)offset,buffer,size,&e)) {
            rc=pfs_error(&e); goto done;
        }
        rc=(int)size;
    } else {
        ssize_t wrote=pwrite(fileno(n->detached),buffer,size,offset);
        if (wrote<0) { rc=-errno; goto done; }
        rc=(int)wrote;
    }
    uint64_t end=(uint64_t)offset+(uint64_t)rc;
    refresh_node(fs,n,end>n->size ? end : n->size);
done:
    pthread_mutex_unlock(&fs->mutex); return rc;
}
static int fs_flush(const char *path, struct fuse_file_info *fi)
{
    struct fusepfs3 *fs = fs_state();
    struct pfs3_error error = {{0}};
    int rc;
    (void)path;
    if (!handle_of(fi)) return -EBADF;
    pthread_mutex_lock(&fs->mutex);
    rc = pfs3_sync(&fs->volume, &error) ? 0 : pfs_error(&error);
    pthread_mutex_unlock(&fs->mutex); return rc;
}
static int fs_fsync(const char *path, int datasync, struct fuse_file_info *fi)
{
    (void)datasync; return fs_flush(path, fi);
}
static int fs_release(const char *path, struct fuse_file_info *fi)
{
    struct fusepfs3 *fs = fs_state();
    struct open_file *h = handle_of(fi);
    (void)path;
    pthread_mutex_lock(&fs->mutex);
    if (h) { if (--h->node->refs == 0) drop_node(fs, h->node); free(h); }
    fi->fh = 0;
    pthread_mutex_unlock(&fs->mutex);
    return 0;
}
static int fs_truncate(const char *path, off_t size, struct fuse_file_info *fi)
{
    struct fusepfs3 *fs = fs_state();
    struct open_file *h = handle_of(fi);
    struct file_node *n = h ? h->node : NULL;
    int rc = 0;
    if (fs->read_only) return -EROFS;
    if (size < 0) return -EINVAL;
    if ((uint64_t)size > pfs3_file_size_limit(&fs->volume)) return -EFBIG;
    if (h && (h->flags & O_ACCMODE) == O_RDONLY) return -EBADF;
    pthread_mutex_lock(&fs->mutex);
    if (fs->image.poisoned) rc = -EIO;
    else if (!n) rc = node_for_path(fs, path, &n);
    if (!rc) rc = resize_node(fs, n, (uint64_t)size);
    if (n && !n->refs) drop_node(fs, n);
    pthread_mutex_unlock(&fs->mutex); return rc;
}
static int fs_mkdir(const char *path, mode_t mode)
{
    if (invalid_linux_path(path)) return -EINVAL;
    struct fusepfs3 *fs = fs_state();
    struct pfs3_error error = {{0}};
    int rc;
    (void)mode;
    if (fs->read_only) return -EROFS;
    pthread_mutex_lock(&fs->mutex);
    rc = pfs3_make_directory(&fs->volume, path, &error) ? 0 : pfs_error(&error);
    pthread_mutex_unlock(&fs->mutex); return rc;
}
static int remove_path(const char *path, bool directory)
{
    struct fusepfs3 *fs = fs_state();
    struct pfs3_error error = {{0}};
    struct pfs3_dir_entry entry;
    bool root = false;
    int rc;
    if (fs->read_only) return -EROFS;
    pthread_mutex_lock(&fs->mutex);
    rc = lookup_locked(fs, path, &entry, &root);
    if (!rc && root) rc = -EBUSY;
    if (!rc && directory != pfs3_type_is_directory(entry.type)) rc = directory ? -ENOTDIR : -EISDIR;
    if (!rc) {
        struct file_node *n = find_node(fs,entry.anode);
        rc=preserve(fs,n);
        if (!rc && !pfs3_remove_object(&fs->volume,path,false,&error)) rc=pfs_error(&error);
        finish_detach(n,rc);
    }
    pthread_mutex_unlock(&fs->mutex); return rc;
}
static int fs_unlink(const char *path) { return remove_path(path, false); }
static int fs_rmdir(const char *path) { return remove_path(path, true); }
/* libPFS3 names are case-insensitive. Compare at a component boundary so a
 * move of /a never rewrites /abc, and alternate spelling cannot stale handles. */
static bool path_under(const char *path, const char *parent)
{
    size_t len = strlen(parent);
    return strncasecmp(path, parent, len) == 0 && (path[len] == 0 || path[len] == '/');
}
static int fs_rename(const char *from, const char *to, unsigned int flags)
{
    if (invalid_linux_path(from) || invalid_linux_path(to)) return -EINVAL;
    struct fusepfs3 *fs = fs_state();
    struct pfs3_error error = {{0}};
    struct pfs3_dir_entry source, destination;
    bool source_root = false, dest_root = false;
    int rc, dest_rc;
    size_t from_len, to_len;
    if (fs->read_only) return -EROFS;
    if (flags & 2u) return -EOPNOTSUPP; /* RENAME_EXCHANGE not implemented. */
    if (flags & ~1u) return -EINVAL; /* only RENAME_NOREPLACE is supported */
    if (!from || !to) return -EINVAL;
    from_len = strlen(from); to_len = strlen(to);
    pthread_mutex_lock(&fs->mutex);
    rc = lookup_locked(fs, from, &source, &source_root);
    dest_rc = lookup_locked(fs, to, &destination, &dest_root);
    if (!rc && (source_root || (!dest_rc && dest_root))) rc = -EBUSY;
    if (!rc && dest_rc && dest_rc != -ENOENT) rc = dest_rc;
    /* Preflight every open descendant BEFORE mutating the filesystem. */
    if (!rc) for (struct file_node *n = fs->files; n; n = n->next) {
        if (n->linked && path_under(n->path, from) &&
            to_len + strlen(n->path) - from_len >= sizeof(n->path)) { rc = -ENAMETOOLONG; break; }
    }
    struct file_node *old = NULL;
    if (!rc && !dest_rc && destination.anode != source.anode) {
        old=find_node(fs,destination.anode);
        rc=preserve(fs,old);
    }
    if (!rc && !pfs3_rename_replace(&fs->volume, from, to, !(flags & 1u), &error))
        rc = pfs_error(&error);
    finish_detach(old,rc);
    if (!rc) {
        for (struct file_node *n = fs->files; n; n = n->next) {
            if (n->linked && path_under(n->path, from)) {
                char changed[PFS3_MAX_PATH];
                memcpy(changed, to, to_len);
                strcpy(changed + to_len, n->path + from_len);
                strcpy(n->path, changed);
            }
        }
    }
    pthread_mutex_unlock(&fs->mutex); return rc;
}

static int fs_chmod(const char *path, mode_t mode, struct fuse_file_info *fi)
{
    struct fusepfs3 *fs = fs_state();
    struct open_file *h = handle_of(fi);
    struct pfs3_dir_entry entry;
    struct pfs3_error error = {{0}};
    bool root = false;
    uint8_t protection;
    int rc = 0;
    if (fs->read_only) return -EROFS;
    pthread_mutex_lock(&fs->mutex);
    if (fs->image.poisoned) rc = -EIO;
    else if (h && !h->node->linked) entry = h->node->entry;
    else rc = lookup_locked(fs, h ? h->node->path : path, &entry, &root);
    if (!rc && root) rc = -EPERM;
    if (!rc) {
        protection = entry.protection;
        if (mode & 0444) protection &= (uint8_t)~0x08u; else protection |= 0x08u;
        if (mode & 0222) protection &= (uint8_t)~0x05u; else protection |= 0x05u;
        if (mode & 0111) protection &= (uint8_t)~0x02u; else protection |= 0x02u;
        if ((!h || h->node->linked) &&
            !pfs3_set_protection(&fs->volume, h ? h->node->path : path, protection, &error)) rc = pfs_error(&error);
        if (!rc && h) h->node->entry.protection = protection;
    }
    pthread_mutex_unlock(&fs->mutex); return rc;
}

static int fs_access(const char *path, int mask)
{
    struct stat st;
    int rc = fs_getattr(path, &st, NULL);
    if (rc != 0) return rc;
    if ((mask & W_OK) && fs_state()->read_only) return -EROFS;
    return 0;
}

static int fs_statfs(const char *path, struct statvfs *st)
{
    struct fusepfs3 *fs = fs_state();
    (void)path;
    memset(st, 0, sizeof(*st));
    pthread_mutex_lock(&fs->mutex);
    st->f_bsize = st->f_frsize = fs->volume.fs_block_size;
    st->f_blocks = fs->volume.root.disksize_blocks;
    st->f_bfree = fs->volume.root.blocks_free;
    st->f_bavail = fs->volume.root.blocks_free > fs->volume.root.always_free
        ? fs->volume.root.blocks_free - fs->volume.root.always_free : 0;
    st->f_namemax = PFS3_MAX_NAME;
    st->f_flag = fs->read_only ? ST_RDONLY : 0;
    pthread_mutex_unlock(&fs->mutex);
    return 0;
}

static int fs_getxattr(const char *path, const char *name, char *value, size_t size)
{
    struct fusepfs3 *fs = fs_state();
    struct pfs3_dir_entry entry;
    bool root = false;
    const void *source;
    size_t length;
    uint8_t protection;
    int rc;
    pthread_mutex_lock(&fs->mutex);
    rc = lookup_locked(fs, path, &entry, &root);
    if (rc == 0 && strcmp(name, "user.amiga.comment") == 0) {
        source = entry.comment; length = strlen(entry.comment);
    } else if (rc == 0 && strcmp(name, "user.amiga.protection") == 0) {
        protection = entry.protection; source = &protection; length = 1;
    } else if (rc == 0) {
        rc = -ENODATA; source = NULL; length = 0;
    } else { source = NULL; length = 0; }
    if (rc == 0 && value != NULL) {
        if (size < length) rc = -ERANGE; else memcpy(value, source, length);
    }
    pthread_mutex_unlock(&fs->mutex);
    return rc != 0 ? rc : (int)length;
}

static int fs_listxattr(const char *path, char *list, size_t size)
{
    static const char names[] = "user.amiga.comment\0user.amiga.protection";
    struct stat st;
    int rc = fs_getattr(path, &st, NULL);
    if (rc != 0) return rc;
    if (list == NULL) return (int)sizeof(names);
    if (size < sizeof(names)) return -ERANGE;
    memcpy(list, names, sizeof(names));
    return (int)sizeof(names);
}

static int fs_setxattr(const char *path, const char *name, const char *value,
                       size_t size, int flags)
{
    if (invalid_linux_path(path)) return -EINVAL;
    struct fusepfs3 *fs = fs_state();
    struct pfs3_error error = {{0}};
    char comment[256];
    bool ok = false;
    int rc = 0;
    (void)flags;
    if (fs->read_only) return -EROFS;
    pthread_mutex_lock(&fs->mutex);
    if (strcmp(name, "user.amiga.comment") == 0) {
        if (size > 255u) rc = -E2BIG;
        else {
            memcpy(comment, value, size); comment[size] = '\0';
            ok = pfs3_set_comment(&fs->volume, path, comment, &error);
        }
    } else if (strcmp(name, "user.amiga.protection") == 0) {
        if (size != 1u) rc = -EINVAL;
        else ok = pfs3_set_protection(&fs->volume, path, (uint8_t)value[0], &error);
    } else rc = -EOPNOTSUPP;
    if (rc == 0 && (!ok || !pfs3_sync(&fs->volume, &error))) rc = pfs_error(&error);
    pthread_mutex_unlock(&fs->mutex);
    return rc;
}

static void *fs_init(struct fuse_conn_info *conn, struct fuse_config *cfg)
{
    /* No kernel writeback or stale path/attribute caches in this safety release.
     * nullpath_ok enables handle-based operations after rename/unlink. */
    conn->want &= ~(unsigned int)FUSE_CAP_WRITEBACK_CACHE;
    cfg->direct_io = 1; cfg->kernel_cache = 0;
    cfg->entry_timeout = cfg->attr_timeout = cfg->negative_timeout = 0;
    cfg->nullpath_ok = 1; cfg->hard_remove = 1;
    return fs_state();
}
static void fs_destroy(void *private_data)
{
    struct fusepfs3 *fs = private_data;
    pthread_mutex_lock(&fs->mutex);
    while (fs->files) drop_node(fs, fs->files);
    pfs3_image_close(&fs->image);
    pthread_mutex_unlock(&fs->mutex);
    pthread_mutex_destroy(&fs->mutex);
}

static const struct fuse_operations operations = {
    .opendir = fs_opendir, .releasedir = fs_releasedir,
    .getattr = fs_getattr, .readdir = fs_readdir, .open = fs_open,
    .create = fs_create, .read = fs_read, .write = fs_write,
    .flush = fs_flush, .fsync = fs_fsync, .release = fs_release,
    .truncate = fs_truncate, .mkdir = fs_mkdir, .unlink = fs_unlink,
    .rmdir = fs_rmdir, .rename = fs_rename, .chmod = fs_chmod,
    .access = fs_access, .statfs = fs_statfs,
    .getxattr = fs_getxattr, .listxattr = fs_listxattr, .setxattr = fs_setxattr,
    .init = fs_init, .destroy = fs_destroy,
};

#define BACKUP_IO_CHUNK (256u * 1024u)

static ssize_t read_retry(int fd, void *buffer, size_t size)
{
    ssize_t result;
    do {
        result = read(fd, buffer, size);
    } while (result < 0 && errno == EINTR);
    return result;
}

static bool copy_all(int source, int destination)
{
    unsigned char *buffer = malloc(BACKUP_IO_CHUNK);
    bool ok = false;
    int saved;

    if (buffer == NULL) {
        errno = ENOMEM;
        return false;
    }
    /* Destination is a new exclusive file. Keep zero runs sparse, then
     * compare all logical bytes, including the holes, before publishing. */
    static const unsigned char zero[BACKUP_IO_CHUNK];
    off_t length = 0;
    if (lseek(source, 0, SEEK_SET) < 0) goto done;
    for (;;) {
        ssize_t got = read_retry(source, buffer, BACKUP_IO_CHUNK);
        ssize_t written = 0;
        if (got < 0) break;
        if (got == 0) { ok = ftruncate(destination, length) == 0; break; }
        length += got;
        if (!memcmp(buffer, zero, (size_t)got)) {
            if (lseek(destination, got, SEEK_CUR) < 0) goto done;
            continue;
        }
        while (written < got) {
            ssize_t rc = write(destination, buffer + written,
                               (size_t)(got - written));
            if (rc < 0 && errno == EINTR) continue;
            if (rc <= 0) goto done;
            written += rc;
        }
    }
done:
    saved = errno;
    free(buffer);
    errno = saved;
    return ok;
}

static bool files_equal(int a, int b)
{
    unsigned char *buffers = malloc(BACKUP_IO_CHUNK * 2u);
    unsigned char *aa;
    unsigned char *bb;
    bool equal = false;
    int saved;

    if (buffers == NULL) {
        errno = ENOMEM;
        return false;
    }
    aa = buffers;
    bb = buffers + BACKUP_IO_CHUNK;
    if (lseek(a, 0, SEEK_SET) < 0 || lseek(b, 0, SEEK_SET) < 0) goto done;
    for (;;) {
        ssize_t na = read_retry(a, aa, BACKUP_IO_CHUNK);
        ssize_t nb;
        if (na < 0) break;
        nb = read_retry(b, bb, BACKUP_IO_CHUNK);
        if (nb < 0 || na != nb) break;
        if (na == 0) { equal = true; break; }
        if (memcmp(aa, bb, (size_t)na) != 0) break;
    }
done:
    saved = errno;
    free(buffers);
    errno = saved;
    return equal;
}

static bool make_verified_backup(struct fusepfs3 *fs, const char *directory,
                                 char *message, size_t message_size)
{
    const char *leaf = strrchr(fs->image_path, '/');
    char stamp[48];
    struct tm now_tm;
    time_t now = time(NULL);
    struct timespec precise;
    char temporary_path[PATH_MAX];
    int source = -1, destination = -1, directory_fd = -1;
    bool ok = false;
    bool published = false;
    leaf = leaf != NULL ? leaf + 1 : fs->image_path;
    localtime_r(&now, &now_tm);
    clock_gettime(CLOCK_REALTIME, &precise);
    strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &now_tm);
    if (snprintf(fs->backup_path, sizeof(fs->backup_path), "%s/%s.%s.%ld.bak",
                 directory, leaf, stamp,
                 (long)(precise.tv_nsec ^ (long)getpid())) >= (int)sizeof(fs->backup_path)) {
        snprintf(message, message_size, "backup path is too long"); return false;
    }
    if (snprintf(temporary_path, sizeof(temporary_path), "%s.partial",
                 fs->backup_path) >= (int)sizeof(temporary_path)) {
        snprintf(message, message_size, "temporary backup path is too long"); return false;
    }
    source = fcntl(fileno(fs->image.fp), F_DUPFD_CLOEXEC, 0);
    destination = open(temporary_path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (source < 0 || destination < 0) goto done;
    if (!copy_all(source, destination) || fsync(destination) != 0 ||
        !files_equal(source, destination)) goto done;
    if (rename(temporary_path, fs->backup_path) != 0) goto done;
    published = true;
    directory_fd = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory_fd < 0 || fsync(directory_fd) != 0) goto done;
    ok = true;
done:
    if (directory_fd >= 0) close(directory_fd);
    if (destination >= 0) close(destination);
    if (source >= 0) close(source);
    if (!ok) {
        int saved = errno;
        unlink(temporary_path);
        if (published) unlink(fs->backup_path);
        snprintf(message, message_size, "verified backup failed: %s", strerror(saved));
    }
    return ok;
}

static int probe_image(const char *path)
{
    struct pfs3_image image = {0};
    struct pfs3_partition partitions[PFS3_MAX_PARTITIONS];
    struct pfs3_error error = {{0}};
    struct pfs3_volume volume;
    struct pfs3_open_options options = {0};
    int count;
    if (!pfs3_image_open(&image, path, &error)) {
        fprintf(stderr, "error: %s\n", error.message); return 1;
    }
    count = pfs3_scan_partitions(&image, partitions, PFS3_MAX_PARTITIONS, &error);
    if (count > 0) {
        int supported = 0;
        for (int i = 0; i < count; i++) {
            char type[16];
            struct pfs3_open_options partition_options = {0};
            struct pfs3_volume partition_volume;
            memset(&error, 0, sizeof(error));
            partition_options.partition_set = true;
            partition_options.partition_index = partitions[i].index;
            /* Real RDBs commonly advertise PDS\0 in the partition table even
             * though the mounted root is PFS\1/PFS\2. Probe the volume rather
             * than trusting the outer DosType label. */
            if (!pfs3_volume_open(&partition_volume, &image,
                                  &partition_options, &error)) continue;
            pfs3_format_dostype(partition_volume.root.disk_type, type);
            printf("%u\t%s\t%s\t%" PRIu64 "\n", partitions[i].index,
                   partitions[i].name, type, partitions[i].size_bytes);
            supported++;
        }
        pfs3_image_close(&image);
        if (supported > 0) return 0;
        fprintf(stderr, "error: no supported PFS3 partition was found\n");
        return 1;
    }
    memset(&error, 0, sizeof(error));
    if (pfs3_volume_open(&volume, &image, &options, &error)) {
        char type[16];
        pfs3_format_dostype(volume.root.disk_type, type);
        printf("raw\t%s\t%s\t%" PRIu64 "\n", volume.root.volume_name,
               type, image.size_bytes);
        pfs3_image_close(&image); return 0;
    }
    fprintf(stderr, "error: no supported PFS3 volume: %s\n", error.message);
    pfs3_image_close(&image);
    return 1;
}

static void usage(FILE *stream, const char *program)
{
    fprintf(stream,
        "FUSEpfs3 " PFS3_LINUX_VERSION " (libPFS3 " PFS3_LINUX_VERSION ")\n"
        "Usage:\n"
        "  %s --probe IMAGE\n"
        "  %s [OPTIONS] IMAGE MOUNTPOINT\n"
        "\n"
        "Options:\n"
        "  --read-only       mount read-only (default)\n"
        "  --read-write      enable writes; requires a verified backup\n"
        "  --partition N     mount RDB partition index N\n"
        "  --backup-dir DIR  create and verify a backup before writing\n"
        "  --no-backup       skip backup for a disposable test copy\n"
        "  --help            show this help\n"
        "  --version         show the version\n", program, program);
}

int main(int argc, char **argv)
{
    struct fusepfs3 fs;
    struct pfs3_error error = {{0}};
    char *image = NULL, *mountpoint = NULL, *backup_dir = NULL;
    bool probe = false, skip_backup = false;
    char message[512] = {0};
    char foreground_option[] = "-f";
    char single_thread_option[] = "-s";
    char option_marker[] = "-o";
    char read_only_options[] =
        "ro,auto_unmount,default_permissions,fsname=FUSEpfs3";
    char writable_options[] =
        "rw,auto_unmount,default_permissions,fsname=FUSEpfs3";
    int partition = -1;
    int fuse_argc;
    char *fuse_argv[9];
    memset(&fs, 0, sizeof(fs));
    fs.uid = getuid(); fs.gid = getgid(); fs.read_only = true;
    pthread_mutex_init(&fs.mutex, NULL);
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--probe") == 0 && i + 1 < argc) { probe = true; image = argv[++i]; }
        else if (strcmp(argv[i], "--image") == 0 && i + 1 < argc) image = argv[++i];
        else if (strcmp(argv[i], "--mountpoint") == 0 && i + 1 < argc) mountpoint = argv[++i];
        else if (strcmp(argv[i], "--backup-dir") == 0 && i + 1 < argc) backup_dir = argv[++i];
        else if (strcmp(argv[i], "--no-backup") == 0) skip_backup = true;
        else if (strcmp(argv[i], "--partition") == 0 && i + 1 < argc) partition = atoi(argv[++i]);
        else if (strcmp(argv[i], "--read-only") == 0) fs.read_only = true;
        else if (strcmp(argv[i], "--read-write") == 0) fs.read_only = false;
        else if (strcmp(argv[i], "--help") == 0) { usage(stdout, argv[0]); return 0; }
        else if (strcmp(argv[i], "--version") == 0) {
            puts("FUSEpfs3 " PFS3_LINUX_VERSION " (libPFS3 " PFS3_LINUX_VERSION ")"); return 0;
        }
        else if (argv[i][0] != '-' && image == NULL) image = argv[i];
        else if (argv[i][0] != '-' && mountpoint == NULL) mountpoint = argv[i];
        else { usage(stderr, argv[0]); return 2; }
    }
    if (probe && image != NULL) return probe_image(image);
    if (image == NULL || mountpoint == NULL) { usage(stderr, argv[0]); return 2; }
    if (skip_backup && backup_dir != NULL) {
        fprintf(stderr, "error: choose either --backup-dir or --no-backup\n"); return 2;
    }
    if (fs.read_only && skip_backup) {
        fprintf(stderr, "error: --no-backup applies only to writable mounts\n"); return 2;
    }
    if (snprintf(fs.image_path, sizeof(fs.image_path), "%s", image) >= (int)sizeof(fs.image_path)) {
        fprintf(stderr, "error: image path is too long\n"); return 1;
    }
    if (!(fs.read_only ? pfs3_image_open(&fs.image, image, &error)
                        : pfs3_image_open_rw(&fs.image, image, &error))) {
        fprintf(stderr, "error: %s\n", error.message); return 1;
    }
    if (fs.image.recovered) fprintf(stderr, "Recovered interrupted transaction before mounting.\n");
    if (!fs.read_only && !skip_backup &&
        (backup_dir == NULL || !make_verified_backup(&fs, backup_dir, message, sizeof(message)))) {
        fprintf(stderr, "error: %s\n", backup_dir == NULL ?
                "writable mount requires --backup-dir" : message);
        pfs3_image_close(&fs.image); return 1;
    }
    if (partition >= 0) {
        fs.options.partition_set = true;
        fs.options.partition_index = (unsigned)partition;
    }
    if (!pfs3_volume_open(&fs.volume, &fs.image, &fs.options, &error)) {
        fprintf(stderr, "error: %s\n", error.message);
        pfs3_image_close(&fs.image); return 1;
    }
    if (!fs.read_only && !pfs3_volume_write_supported(&fs.volume, &error)) {
        fprintf(stderr, "error: this volume requires read-only access: %s\n", error.message);
        pfs3_image_close(&fs.image); return 1;
    }
    fuse_argc = 0;
    fuse_argv[fuse_argc++] = argv[0];
    fuse_argv[fuse_argc++] = foreground_option;
    fuse_argv[fuse_argc++] = single_thread_option;
    fuse_argv[fuse_argc++] = option_marker;
    fuse_argv[fuse_argc++] = fs.read_only
        ? read_only_options : writable_options;
    fuse_argv[fuse_argc++] = mountpoint;
    fuse_argv[fuse_argc] = NULL;
    fprintf(stdout, "FUSEpfs3 %s mount: %s (%s)%s%s\n",
            fs.read_only ? "read-only" : "writable", image,
            fs.volume.root.volume_name,
            fs.read_only ? "" : (skip_backup ? "\nBackup: skipped for disposable test copy" : "\nVerified backup: "),
            fs.read_only || skip_backup ? "" : fs.backup_path);
    fflush(stdout);
    return fuse_main(fuse_argc, fuse_argv, &operations, &fs);
}
