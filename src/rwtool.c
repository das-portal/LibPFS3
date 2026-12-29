#define _POSIX_C_SOURCE 200809L
#include "pfs3.h"

#include <errno.h>
#include <strings.h>
#include <unistd.h>
#include <sys/stat.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void usage(const char *p)
{
    fprintf(stderr,
        "Experimental PFS3 writer — use disposable HDF copies only\n"
        "Usage:\n"
        "  %s format IMAGE [SIZE_MB] [VOLUME]\n"
        "  %s put IMAGE HOST_FILE PFS_PATH\n"
        "  %s append IMAGE HOST_FILE PFS_PATH\n"
        "  %s truncate IMAGE PFS_PATH SIZE\n"
        "  %s mkdir IMAGE PFS_PATH\n"
        "  %s rm IMAGE PFS_PATH [--recursive]\n"
        "  %s mv IMAGE OLD_PATH NEW_PATH\n"
        "  %s comment IMAGE PFS_PATH TEXT\n"
        "  %s protect IMAGE PFS_PATH HEX_BYTE\n"
        "  %s verify IMAGE\n"
        "  %s cat IMAGE PFS_PATH\n"
        "  %s recover IMAGE\n"
        "  Optional after any non-format command: --partition INDEX (RDB, one-based)\n", p,p,p,p,p,p,p,p,p,p,p,p);
}

static bool parse_u64(const char *text, uint64_t *result)
{
    char *end = NULL;
    if (!text || !*text || *text == '-') return false;
    errno = 0;
    unsigned long long value = strtoull(text, &end, 0);
    if (errno || !end || *end) return false;
    *result = (uint64_t)value;
    return true;
}

#define SMALL_INPUT_LIMIT (16u * 1024u * 1024u)

static bool read_host(const char *path, uint8_t **data, size_t *size, struct pfs3_error *e)
{
    FILE *fp = fopen(path, "rb");
    off_t n;
    uint8_t *buf;
    if (!fp) { snprintf(e->message, sizeof(e->message), "cannot open '%s': %s", path, strerror(errno)); return false; }
    if (fseeko(fp, 0, SEEK_END) != 0 || (n = ftello(fp)) < 0 || fseeko(fp, 0, SEEK_SET) != 0) {
        snprintf(e->message, sizeof(e->message), "cannot size '%s'", path); fclose(fp); return false;
    }
    if ((uint64_t)n > SMALL_INPUT_LIMIT) {
        snprintf(e->message, sizeof e->message, "whole-file append/input limited to 16 MiB; use put for streaming");
        fclose(fp); return false;
    }
    buf = malloc(n ? (size_t)n : 1u);
    if (!buf) { snprintf(e->message, sizeof(e->message), "out of memory"); fclose(fp); return false; }
    if (n && fread(buf, 1, (size_t)n, fp) != (size_t)n) {
        snprintf(e->message, sizeof(e->message), "cannot read '%s'", path); free(buf); fclose(fp); return false;
    }
    fclose(fp); *data = buf; *size = (size_t)n; return true;
}

/* Keep the existing destination intact until the last rename. A crash can
 * leave a visible staging file. Never reuse or delete a pre-existing name. */
static bool stream_put(struct pfs3_volume *v, const char *host, const char *path,
                       struct pfs3_error *e)
{
    FILE *in=fopen(host,"rb");
    if (!in) { snprintf(e->message,sizeof e->message,"open: %s",strerror(errno)); return false; }
    uint64_t limit = pfs3_file_size_limit(v);
    struct stat st;
    if (fstat(fileno(in), &st) || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        (uint64_t)st.st_size > limit) {
        snprintf(e->message, sizeof e->message, "input is not a regular file or exceeds volume file size limit (%" PRIu64 " bytes)", limit);
        fclose(in); return false;
    }
    char tmp[64];
    snprintf(tmp,sizeof tmp,"/lp3-%lx.tmp",(unsigned long)getpid());
    bool ok=false;
    const char *base=strrchr(path,'/');
    if (!strcasecmp(base ? base+1 : path,tmp+1)) goto done;
    struct pfs3_dir_entry dest;
    bool root=false;
    bool exists=pfs3_lookup_path(v,path,&dest,&root,e);
    if (exists && (root || dest.type!=-3)) goto done;
    if (!pfs3_write_file(v,tmp,NULL,0,false,e)) goto done;
    static unsigned char buf[256*1024];
    uint64_t offset=0;
    for (;;) {
        size_t n=fread(buf,1,sizeof buf,in);
        if (ferror(in) || offset > limit || (uint64_t)n > limit - offset) {
            snprintf(e->message,sizeof e->message,"input error or file exceeds volume file size limit");
            goto cleanup;
        }
        if (!n) break;
        if (!pfs3_write_range(v,tmp,offset,buf,n,e)) goto cleanup;
        offset+=n;
    }
    if (exists && (!pfs3_set_comment(v,tmp,dest.comment,e) ||
                   !pfs3_set_protection(v,tmp,dest.protection,e))) goto cleanup;
    ok=pfs3_rename_replace(v,tmp,path,exists,e);
cleanup:
    if (!ok && !v->image->poisoned) {
        struct pfs3_error ignored={{0}};
        (void)pfs3_remove_object(v,tmp,false,&ignored);
    }
done:
    fclose(in);
    return ok;
}

static bool open_volume(const char *path, struct pfs3_image *image, struct pfs3_volume *v,
                        struct pfs3_error *e, bool writable, const struct pfs3_open_options *o)
{
    if (!(writable ? pfs3_image_open_rw(image, path, e) : pfs3_image_open(image, path, e))) return false;
    if (!pfs3_volume_open(v, image, o, e)) { pfs3_image_close(image); return false; }
    return true;
}

int main(int argc, char **argv)
{
    struct pfs3_image image = {0};
    struct pfs3_volume v;
    struct pfs3_error e = {{0}};
    uint8_t *data = NULL;
    size_t size = 0;
    bool ok = false;
    if (argc == 2 && strcmp(argv[1], "--version") == 0) { puts("libPFS3 " PFS3_LINUX_VERSION); return 0; }
    if (argc < 3) { usage(argv[0]); return 2; }
    if (strcmp(argv[1], "format") == 0) {
        uint64_t mb = 32;
        if (argc > 5 || (argc > 3 && (!parse_u64(argv[3], &mb) || mb > UINT64_MAX/(1024u*1024u)))) {
            fprintf(stderr, "error: invalid image size\n"); return 2;
        }
        const char *name = argc > 4 ? argv[4] : "PFS3LAB";
        ok = pfs3_lab_format(argv[2], (uint64_t)mb * 1024u * 1024u, name, &e);
        if (ok) printf("Created guarded LAB1 image: %s (%" PRIu64 " MiB)\n", argv[2], mb);
        goto done;
    }
    struct pfs3_open_options o = {0};
    if (argc >= 5 && !strcmp(argv[argc-2], "--partition")) {
        uint64_t index;
        if (!parse_u64(argv[argc-1], &index) || index < 1 || index > PFS3_MAX_PARTITIONS) {
            fprintf(stderr, "error: invalid partition index\n");
            return 2;
        }
        o.partition_set = true;
        o.partition_index = (unsigned)index;
        argc -= 2;
    }
    bool writable = strcmp(argv[1], "verify") != 0 && strcmp(argv[1], "cat") != 0;
    if (!open_volume(argv[2], &image, &v, &e, writable, &o)) goto done;
    if (writable && strcmp(argv[1], "recover") &&
        !pfs3_volume_write_supported(&v, &e)) goto done;
    if (strcmp(argv[1], "put") == 0 && argc == 5) {
        struct stat st;
        if (stat(argv[3],&st) || !S_ISREG(st.st_mode) || st.st_size < 0) {
            snprintf(e.message, sizeof e.message, "input must be a readable regular file");
        } else if ((uint64_t)st.st_size > pfs3_file_size_limit(&v)) {
            snprintf(e.message, sizeof e.message, "input exceeds volume file size limit");
        } else if (st.st_size > SMALL_INPUT_LIMIT)
            ok=stream_put(&v,argv[3],argv[4],&e);
        else if (read_host(argv[3], &data, &size, &e)) ok = pfs3_write_file(&v, argv[4], data, size, true, &e);
    } else if (strcmp(argv[1], "append") == 0 && argc == 5) {
        if (read_host(argv[3], &data, &size, &e)) ok = pfs3_append_file(&v, argv[4], data, size, &e);
    } else if (strcmp(argv[1], "truncate") == 0 && argc == 5) {
        uint64_t length;
        if (parse_u64(argv[4], &length)) ok = pfs3_truncate_file(&v, argv[3], length, &e);
        else snprintf(e.message, sizeof e.message, "invalid length");
    } else if (strcmp(argv[1], "mkdir") == 0 && argc == 4) {
        ok = pfs3_make_directory(&v, argv[3], &e);
    } else if (strcmp(argv[1], "rm") == 0 && (argc == 4 || argc == 5)) {
        ok = pfs3_remove_object(&v, argv[3], argc == 5 && strcmp(argv[4], "--recursive") == 0, &e);
    } else if (strcmp(argv[1], "mv") == 0 && argc == 5) {
        ok = pfs3_rename_object(&v, argv[3], argv[4], &e);
    } else if (strcmp(argv[1], "comment") == 0 && argc == 5) {
        ok = pfs3_set_comment(&v, argv[3], argv[4], &e);
    } else if (strcmp(argv[1], "protect") == 0 && argc == 5) {
        ok = pfs3_set_protection(&v, argv[3], (uint8_t)strtoul(argv[4], NULL, 16), &e);
    } else if (strcmp(argv[1], "verify") == 0 && argc == 3) {
        ok = pfs3_verify(&v, &e);
        if (ok) puts("PFS3 image verification: PASS");
    } else if (strcmp(argv[1], "recover") == 0 && argc == 3) {
        ok = pfs3_verify(&v, &e);
        if (ok) puts(image.recovered ? "Journal recovered; image verification: PASS" : "No pending journal; image verification: PASS");
    } else if (strcmp(argv[1], "cat") == 0 && argc == 4) {
        struct pfs3_dir_entry entry;
        bool root=false;
        static uint8_t buf[262144];
        ok=pfs3_lookup_path(&v,argv[3],&entry,&root,&e) && !root && entry.type==-3;
        for (uint64_t off=0; ok && off<entry.size;) {
            size_t n=entry.size-off<sizeof buf ? (size_t)(entry.size-off) : sizeof buf;
            ok=pfs3_read_range(&v,argv[3],off,buf,n,&e) && fwrite(buf,1,n,stdout)==n;
            off+=n;
        }
        if (fflush(stdout)) ok=false;
    } else {
        usage(argv[0]); pfs3_image_close(&image); return 2;
    }
    if (ok && strcmp(argv[1], "cat") != 0 && strcmp(argv[1], "verify") != 0) {
        if (!pfs3_sync(&v, &e)) ok = false;
    }
done:
    free(data);
    pfs3_image_close(&image);
    if (!ok) { fprintf(stderr, "error: %s\n", e.message[0] ? e.message : "operation failed"); return 1; }
    return 0;
}
