#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#include "pfs3_internal.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

/* All filesystem mutations are staged here, including file data. A complete,
 * synced undo journal is published before any image byte changes. The image's
 * inode is NEVER replaced; its exclusive flock is held throughout recovery,
 * commits and normal use. See docs/TRANSACTIONS.md for the recovery protocol. */
#define PAGE_BYTES 4096u
#define MAX_PAGES 32768u /* 128 MiB touched data; <= 256 MiB page-pair memory. */
#define HEADER_BYTES 64u
#define RECORD_BYTES 16u
#define HASH_INIT UINT64_C(14695981039346656037)
#define HASH_PRIME UINT64_C(1099511628211)

struct page {
    uint64_t offset;
    size_t length;
    unsigned char before[PAGE_BYTES];
    unsigned char after[PAGE_BYTES];
};
struct transaction {
    struct page **pages; /* sorted by image offset */
    size_t count, capacity;
    unsigned depth;
    bool failed;
    struct pfs3_volume *volume;
    struct pfs3_volume saved;
};
struct pfs3_storage {
    int dirfd;
    uint64_t device, inode;
    char leaf[NAME_MAX + 1];
    char journal[NAME_MAX + 1];
    struct transaction *tx;
};

static void terr(struct pfs3_error *error, const char *fmt, ...)
{
    va_list ap;
    if (!error) return;
    va_start(ap, fmt);
    vsnprintf(error->message, sizeof(error->message), fmt, ap);
    va_end(ap);
}
/* Fault hooks exist ONLY in the dedicated test build, never in releases. */
static bool checkpoint(const char *event, uint64_t index)
{
#ifdef PFS3_TEST_HOOKS
    extern int pfs3_test_hook(const char *, uint64_t);
    if (pfs3_test_hook(event, index)) { errno = EIO; return false; }
#else
    (void)event; (void)index;
#endif
    return true;
}
static uint64_t hash_bytes(uint64_t h, const void *data, size_t size)
{
    const unsigned char *p = data;
    while (size--) h = (h ^ *p++) * HASH_PRIME;
    return h;
}
static void put64(unsigned char *p, uint64_t v)
{
    for (unsigned i = 0; i < 8; ++i) { p[i] = (unsigned char)v; v >>= 8; }
}
static uint64_t get64(const unsigned char *p)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < 8; ++i) v |= (uint64_t)p[i] << (8u * i);
    return v;
}
static bool read_at(int fd, void *buffer, size_t size, uint64_t offset)
{
    unsigned char *p = buffer;
    while (size) {
        ssize_t n = pread(fd, p, size, (off_t)offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { if (!n) errno = EIO; return false; }
        p += (size_t)n; size -= (size_t)n; offset += (uint64_t)n;
    }
    return true;
}
static bool write_at(int fd, const void *buffer, size_t size, uint64_t offset)
{
    const unsigned char *p = buffer;
    while (size) {
        ssize_t n = pwrite(fd, p, size, (off_t)offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { if (!n) errno = EIO; return false; }
        p += (size_t)n; size -= (size_t)n; offset += (uint64_t)n;
    }
    return true;
}
static bool sync_fd(int fd, const char *event)
{
    int result;
    if (!checkpoint(event, 0)) return false;
    do { result = fsync(fd); } while (result != 0 && errno == EINTR);
    return result == 0;
}
static void free_tx(struct transaction *tx)
{
    if (!tx) return;
    for (size_t i = 0; i < tx->count; ++i) free(tx->pages[i]);
    free(tx->pages);
    free(tx);
}
static bool image_identity(struct pfs3_image *image, struct pfs3_error *error)
{
    struct stat st;
    struct pfs3_storage *s = image->storage;
    if (fstatat(s->dirfd, s->leaf, &st, AT_SYMLINK_NOFOLLOW) != 0 ||
        !S_ISREG(st.st_mode) || st.st_nlink != 1 ||
        (uint64_t)st.st_dev != s->device || (uint64_t)st.st_ino != s->inode ||
        st.st_size < 0 || (uint64_t)st.st_size != image->size_bytes) {
        terr(error, "image path, size or link identity changed; close and inspect it");
        return false;
    }
    return true;
}
static bool valid_io(struct pfs3_image *image, uint64_t offset, size_t size,
                     struct pfs3_error *error)
{
    if (!image || !image->fp || !image->storage || image->poisoned) {
        terr(error, "image unavailable or recovery required; close and reopen writable");
        return false;
    }
    if (offset > image->size_bytes || size > image->size_bytes - offset ||
        offset > INT64_MAX) {
        terr(error, "I/O outside image at offset=%" PRIu64 " length=%zu", offset, size);
        return false;
    }
    return true;
}
static size_t find_page(const struct transaction *tx, uint64_t offset)
{
    size_t low = 0, high = tx->count;
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        if (tx->pages[mid]->offset < offset) low = mid + 1;
        else high = mid;
    }
    return low;
}
bool pfs3_storage_read(struct pfs3_image *image, uint64_t offset, void *buffer,
                       size_t length, struct pfs3_error *error)
{
    unsigned char *p = buffer;
    struct transaction *tx;
    if (!valid_io(image, offset, length, error)) return false;
    tx = image->storage->tx;
    while (length) {
        uint64_t base = offset - offset % PAGE_BYTES;
        size_t within = (size_t)(offset - base);
        size_t n = PAGE_BYTES - within;
        size_t index = tx ? find_page(tx, base) : 0;
        if (n > length) n = length;
        if (tx && index < tx->count && tx->pages[index]->offset == base)
            memcpy(p, tx->pages[index]->after + within, n);
        else if (!read_at(fileno(image->fp), p, n, offset)) {
            terr(error, "image read failed: %s", strerror(errno)); return false;
        }
        p += n; offset += n; length -= n;
    }
    return true;
}
bool pfs3_storage_write(struct pfs3_image *image, uint64_t offset, const void *buffer,
                        size_t length, struct pfs3_error *error)
{
    const unsigned char *p = buffer;
    struct transaction *tx;
    if (!valid_io(image, offset, length, error)) return false;
    tx = image->storage->tx;
    if (!image->writable || !tx || tx->failed) {
        terr(error, "write outside active transaction or transaction already failed");
        return false;
    }
    if (!checkpoint("stage", offset)) goto fail;
    while (length) {
        uint64_t base = offset - offset % PAGE_BYTES;
        size_t within = (size_t)(offset - base), n = PAGE_BYTES - within;
        size_t index = find_page(tx, base);
        struct page *page;
        if (n > length) n = length;
        if (index == tx->count || tx->pages[index]->offset != base) {
            if (tx->count == MAX_PAGES) {
                terr(error, "transaction memory limit (128 MiB changed pages) exceeded");
                tx->failed = true; return false;
            }
            if (tx->count == tx->capacity) {
                size_t cap = tx->capacity ? tx->capacity * 2 : 16;
                struct page **next = realloc(tx->pages, cap * sizeof(*next));
                if (!next) goto fail;
                tx->pages = next; tx->capacity = cap;
            }
            page = malloc(sizeof(*page));
            if (!page) goto fail;
            page->offset = base;
            page->length = (size_t)((image->size_bytes - base < PAGE_BYTES) ?
                                   image->size_bytes - base : PAGE_BYTES);
            if (!read_at(fileno(image->fp), page->before, page->length, base)) {
                free(page); goto fail;
            }
            memcpy(page->after, page->before, page->length);
            memmove(tx->pages + index + 1, tx->pages + index,
                    (tx->count - index) * sizeof(*tx->pages));
            tx->pages[index] = page; ++tx->count;
        } else page = tx->pages[index];
        memcpy(page->after + within, p, n);
        p += n; offset += n; length -= n;
    }
    return true;
fail:
    tx->failed = true;
    terr(error, "transaction staging failed: %s", strerror(errno));
    return false;
}

/* A zero-length journal means clean. It is deliberately not unlinked: truncating
 * and syncing this marker eliminates directory-unlink ambiguity at commit. */
static bool clear_journal(int fd)
{
    if (!checkpoint("clear_truncate", 0) || ftruncate(fd, 0) != 0) return false;
    return sync_fd(fd, "clear_fsync");
}
static bool restore_pages(struct pfs3_image *image, struct transaction *tx)
{
    for (size_t i = 0; i < tx->count; ++i) {
        struct page *p = tx->pages[i];
        if (!checkpoint("undo_write", i) ||
            !write_at(fileno(image->fp), p->before, p->length, p->offset)) return false;
    }
    return sync_fd(fileno(image->fp), "undo_fsync");
}
/* Validate the complete journal BEFORE changing a single image byte. */
static bool load_journal(struct pfs3_image *image, int fd, struct transaction **out,
                          struct pfs3_error *error)
{
    unsigned char header[HEADER_BYTES], rec[RECORD_BYTES];
    struct stat st;
    struct pfs3_storage *s = image->storage;
    struct transaction *tx = NULL;
    uint64_t count, position = HEADER_BYTES, hash = HASH_INIT;
    if (fstat(fd, &st) != 0 || st.st_size < (off_t)HEADER_BYTES ||
        !read_at(fd, header, sizeof(header), 0)) goto bad;
    count = get64(header + 32);
    if (memcmp(header, "LP3UNDO1", 8) || get64(header + 8) != s->device ||
        get64(header + 16) != s->inode || get64(header + 24) != image->size_bytes ||
        get64(header + 48) != hash_bytes(HASH_INIT, header, 48) ||
        get64(header + 56) != 0 || count == 0 || count > MAX_PAGES ||
        count > (image->size_bytes + PAGE_BYTES - 1) / PAGE_BYTES ||
        (uint64_t)st.st_size > HEADER_BYTES + count * (RECORD_BYTES + PAGE_BYTES)) goto bad;
    tx = calloc(1, sizeof(*tx));
    if (!tx) goto memory;
    tx->pages = calloc((size_t)count, sizeof(*tx->pages));
    if (!tx->pages) goto memory;
    tx->capacity = (size_t)count;
    for (uint64_t i = 0; i < count; ++i) {
        struct page *p;
        uint64_t offset, length;
        if (!read_at(fd, rec, sizeof(rec), position)) goto bad;
        position += sizeof(rec);
        offset = get64(rec); length = get64(rec + 8);
        if (offset % PAGE_BYTES || offset >= image->size_bytes ||
            length != ((image->size_bytes - offset < PAGE_BYTES) ?
                         image->size_bytes - offset : PAGE_BYTES) ||
            (i && offset <= tx->pages[i-1]->offset) ||
            position > (uint64_t)st.st_size || length > (uint64_t)st.st_size - position) goto bad;
        p = calloc(1, sizeof(*p));
        if (!p) goto memory;
        tx->pages[tx->count++] = p;
        p->offset = offset; p->length = (size_t)length;
        if (!read_at(fd, p->before, p->length, position)) goto bad;
        hash = hash_bytes(hash, rec, sizeof(rec));
        hash = hash_bytes(hash, p->before, p->length);
        position += length;
    }
    if (position != (uint64_t)st.st_size || hash != get64(header + 40)) goto bad;
    *out = tx; return true;
memory:
    terr(error, "out of memory reading recovery journal");
    free_tx(tx); return false;
bad:
    terr(error, "recovery journal invalid, truncated or belongs to another image; preserve image AND journal");
    free_tx(tx); return false;
}
static bool check_journal(struct pfs3_image *image, struct pfs3_error *error)
{
    struct pfs3_storage *s = image->storage;
    struct stat st;
    int fd = openat(s->dirfd, s->journal,
                    (image->writable ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_NOFOLLOW);
    struct transaction *tx = NULL;
    bool ok = false;
    if (fd < 0) {
        if (errno == ENOENT) return true;
        terr(error, "cannot inspect recovery journal: %s", strerror(errno)); return false;
    }
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_nlink != 1) {
        terr(error, "unsafe journal file type or link count"); goto done;
    }
    if (st.st_size == 0) { ok = true; goto done; }
    if (!image->writable) {
        terr(error, "recovery required: reopen writable before reading; do not delete the .pfs3-undo file");
        goto done;
    }
    if (!load_journal(image, fd, &tx, error)) goto done;
    if (!restore_pages(image, tx) || !clear_journal(fd)) {
        terr(error, "recovery failed: %s; preserve image AND journal", strerror(errno)); goto done;
    }
    image->recovered = true;
    ok = true;
done:
    free_tx(tx); close(fd); return ok;
}

bool pfs3_storage_open(struct pfs3_image *image, const char *path, bool writable,
                       struct pfs3_error *error)
{
    struct pfs3_storage *s = NULL;
    struct stat st;
    char *copy = NULL, *slash, *directory, *leaf;
    int fd = -1;
    bool ok = false;
    memset(image, 0, sizeof(*image));
    if (!path || strlen(path) >= sizeof(image->path)) {
        terr(error, "image path is too long or missing"); return false;
    }
    s = calloc(1, sizeof(*s));
    if (s) s->dirfd = -1;
    copy = strdup(path);
    if (!s || !copy) { terr(error, "out of memory opening image"); goto done; }
    s->dirfd = -1;
    image->storage = s;
    slash = strrchr(copy, '/');
    if (slash) {
        *slash = '\0'; directory = slash == copy ? "/" : copy; leaf = slash + 1;
    } else { directory = "."; leaf = copy; }
    if (!*leaf || strlen(leaf) + strlen(".pfs3-undo") > NAME_MAX) {
        terr(error, "image filename is too long for a recovery journal"); goto done;
    }
    strcpy(s->leaf, leaf);
    snprintf(s->journal, sizeof(s->journal), "%s.pfs3-undo", leaf);
    s->dirfd = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (s->dirfd < 0) { terr(error, "cannot open image directory: %s", strerror(errno)); goto done; }
    fd = openat(s->dirfd, leaf, (writable ? O_RDWR : O_RDONLY) | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) { terr(error, "cannot open image: %s", strerror(errno)); goto done; }
    if (flock(fd, (writable ? LOCK_EX : LOCK_SH) | LOCK_NB) != 0) {
        terr(error, "image is locked or in use: %s", strerror(errno)); goto done;
    }
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_size < 0) {
        terr(error, "image must be a regular file with exactly one hard link"); goto done;
    }
    image->size_bytes = (uint64_t)st.st_size;
    image->writable = writable;
    strcpy(image->path, path);
    s->device = (uint64_t)st.st_dev; s->inode = (uint64_t)st.st_ino;
    image->fp = fdopen(fd, writable ? "r+b" : "rb");
    if (!image->fp) { terr(error, "fdopen failed: %s", strerror(errno)); goto done; }
    fd = -1;
    if (setvbuf(image->fp, NULL, _IONBF, 0) != 0 ||
        !image_identity(image, error) || !check_journal(image, error)) goto done;
    ok = true;
done:
    free(copy);
    if (fd >= 0) close(fd);
    if (!ok) {
        if (image->fp) { fclose(image->fp); image->fp = NULL; }
        if (s && s->dirfd >= 0) close(s->dirfd);
        free(s); image->storage = NULL;
    }
    return ok;
}
void pfs3_storage_close(struct pfs3_image *image)
{
    if (!image) return;
    if (image->storage) {
        /* Uncommitted staging never touched the image. Failed commits keep the
         * durable journal for the next exclusive writable open. */
        free_tx(image->storage->tx);
        if (image->storage->dirfd >= 0) close(image->storage->dirfd);
        free(image->storage); image->storage = NULL;
    }
    if (image->fp) { fclose(image->fp); image->fp = NULL; }
}
bool pfs3_transaction_begin(struct pfs3_volume *volume, struct pfs3_error *error)
{
    struct pfs3_image *image;
    struct transaction *tx;
    if (!volume || !(image = volume->image) || !image->writable || !image->storage || image->poisoned) {
        terr(error, "writable image unavailable or recovery required"); return false;
    }
    tx = image->storage->tx;
    if (tx) {
        if (tx->volume != volume || tx->failed || tx->depth == UINT_MAX) {
            terr(error, "invalid nested transaction"); return false;
        }
        ++tx->depth; return true;
    }
    if (!image_identity(image, error)) return false;
    tx = calloc(1, sizeof(*tx));
    if (!tx) { terr(error, "out of memory starting transaction"); return false; }
    tx->volume = volume; tx->saved = *volume; tx->depth = 1;
    image->storage->tx = tx;
    return true;
}
static int publish_journal(struct pfs3_image *image, struct transaction *tx,
                           struct pfs3_error *error)
{
    struct pfs3_storage *s = image->storage;
    unsigned char header[HEADER_BYTES] = {0}, rec[RECORD_BYTES];
    uint64_t hash = HASH_INIT, position = HEADER_BYTES;
    char temporary[80];
    int fd = -1;
    bool published = false;
    struct stat st;
    /* No predictable temp overwrite, no symlink following, and no replacing an
     * outstanding journal. Other libPFS3 opens are excluded by the image lock. */
    if (fstatat(s->dirfd, s->journal, &st, AT_SYMLINK_NOFOLLOW) == 0) {
        if (!S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_size != 0) {
            terr(error, "outstanding or unsafe recovery journal; refusing writes"); return -1;
        }
    } else if (errno != ENOENT) {
        terr(error, "cannot inspect journal: %s", strerror(errno)); return -1;
    }
    for (unsigned attempt = 0; attempt < 100; ++attempt) {
        snprintf(temporary, sizeof(temporary), ".pfs3-journal-%ld-%u.partial", (long)getpid(), attempt);
        fd = openat(s->dirfd, temporary, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0 || errno != EEXIST) break;
    }
    if (fd < 0) { terr(error, "cannot create recovery journal: %s", strerror(errno)); return -1; }
    for (size_t i = 0; i < tx->count; ++i) {
        struct page *p = tx->pages[i];
        put64(rec, p->offset); put64(rec + 8, p->length);
        hash = hash_bytes(hash, rec, sizeof(rec));
        hash = hash_bytes(hash, p->before, p->length);
        if (!checkpoint("journal_write", i) ||
            !write_at(fd, rec, sizeof(rec), position) ||
            !write_at(fd, p->before, p->length, position + sizeof(rec))) goto fail;
        position += sizeof(rec) + p->length;
    }
    memcpy(header, "LP3UNDO1", 8);
    put64(header + 8, s->device); put64(header + 16, s->inode);
    put64(header + 24, image->size_bytes); put64(header + 32, tx->count);
    put64(header + 40, hash); put64(header + 48, hash_bytes(HASH_INIT, header, 48));
    if (!checkpoint("journal_header", 0) || !write_at(fd, header, sizeof(header), 0) ||
        !sync_fd(fd, "journal_fsync") || !checkpoint("journal_publish", 0) ||
        renameat(s->dirfd, temporary, s->dirfd, s->journal) != 0) goto fail;
    published = true;
    if (!sync_fd(s->dirfd, "directory_fsync")) goto fail;
    return fd;
fail:
    {
        int saved = errno;
        /* A published journal is valid, but no image bytes have changed yet.
         * Keep it and poison this handle instead of guessing about durability. */
        if (published) image->poisoned = true;
        else (void)unlinkat(s->dirfd, temporary, 0);
        close(fd);
        terr(error, "journal preparation failed: %s%s", strerror(saved),
             published ? "; recovery required" : " (image unchanged)");
    }
    return -1;
}
bool pfs3_transaction_end(struct pfs3_volume *volume, bool success,
                           struct pfs3_error *error)
{
    struct pfs3_image *image = volume->image;
    struct transaction *tx = image->storage->tx;
    int journal = -1;
    bool ok;
    if (!tx || tx->volume != volume) { terr(error, "no matching transaction"); return false; }
    if (!success) tx->failed = true;
    if (--tx->depth) return success && !tx->failed;
    ok = success && !tx->failed;
    if (!ok || tx->count == 0) goto done;
    journal = publish_journal(image, tx, error);
    if (journal < 0) { ok = false; goto done; }
    for (size_t i = 0; i < tx->count; ++i) {
        struct page *p = tx->pages[i];
        if (!checkpoint("image_write", i) ||
            !write_at(fileno(image->fp), p->after, p->length, p->offset)) goto rollback;
    }
    if (!sync_fd(fileno(image->fp), "image_fsync")) goto rollback;
    if (!clear_journal(journal)) {
        /* Image is already fully synced. A failed commit-marker sync means the
         * operation may be old OR new after restart, never partly applied.
         * Stop here so a surviving old journal cannot roll back a later commit. */
        image->poisoned = true; ok = false;
        terr(error, "commit marker sync failed: %s; outcome uncertain, close and reopen writable", strerror(errno));
    }
    goto done;
rollback:
    {
        int saved = errno;
        ok = false;
        if (!restore_pages(image, tx) || !clear_journal(journal)) {
            image->poisoned = true;
            terr(error, "image write failed: %s; rollback incomplete, recovery required", strerror(saved));
        } else terr(error, "image write failed: %s; transaction rolled back", strerror(saved));
    }
done:
    if (!ok) *volume = tx->saved;
    if (journal >= 0) close(journal);
    image->storage->tx = NULL;
    free_tx(tx);
    return ok;
}
bool pfs3_storage_sync(struct pfs3_image *image, struct pfs3_error *error)
{
    if (!valid_io(image, 0, 0, error)) return false;
    if (image->storage->tx) {
        terr(error, "cannot sync an unfinished transaction"); return false;
    }
    if (fflush(image->fp) != 0 || !sync_fd(fileno(image->fp), "explicit_fsync")) {
        terr(error, "image sync failed: %s", strerror(errno)); return false;
    }
    return true;
}
