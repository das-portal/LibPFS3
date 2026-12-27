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
        "  %s recover IMAGE\n", p,p,p,p,p,p,p,p,p,p,p,p);
}

static bool read_host(const char *path, uint8_t **data, size_t *size, struct pfs3_error *e)
{
    FILE *fp = fopen(path, "rb");
    long n;
    uint8_t *buf;
    if (!fp) { snprintf(e->message, sizeof(e->message), "cannot open '%s': %s", path, strerror(errno)); return false; }
    if (fseek(fp, 0, SEEK_END) != 0 || (n = ftell(fp)) < 0 || fseek(fp, 0, SEEK_SET) != 0) {
        snprintf(e->message, sizeof(e->message), "cannot size '%s'", path); fclose(fp); return false;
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
        if (ferror(in) || offset+n>INT32_MAX) {
            snprintf(e->message,sizeof e->message,"input error or file exceeds 2 GiB minus one byte");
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
                        struct pfs3_error *e, bool writable)
{
    struct pfs3_open_options o = {0};
    if (!(writable ? pfs3_image_open_rw(image, path, e) : pfs3_image_open(image, path, e))) return false;
    if (!pfs3_volume_open(v, image, &o, e)) { pfs3_image_close(image); return false; }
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
        unsigned long mb = argc > 3 ? strtoul(argv[3], NULL, 0) : 32;
        const char *name = argc > 4 ? argv[4] : "PFS3LAB";
        ok = pfs3_lab_format(argv[2], (uint64_t)mb * 1024u * 1024u, name, &e);
        if (ok) printf("Created guarded LAB1 image: %s (%lu MiB)\n", argv[2], mb);
        goto done;
    }
    bool writable = strcmp(argv[1], "verify") != 0 && strcmp(argv[1], "cat") != 0;
    if (!open_volume(argv[2], &image, &v, &e, writable)) goto done;
    if (strcmp(argv[1], "put") == 0 && argc == 5) {
        struct stat st;
        if (!stat(argv[3],&st) && st.st_size > (16<<20))
            ok=stream_put(&v,argv[3],argv[4],&e);
        else if (read_host(argv[3], &data, &size, &e)) ok = pfs3_write_file(&v, argv[4], data, size, true, &e);
    } else if (strcmp(argv[1], "append") == 0 && argc == 5) {
        if (read_host(argv[3], &data, &size, &e)) ok = pfs3_append_file(&v, argv[4], data, size, &e);
    } else if (strcmp(argv[1], "truncate") == 0 && argc == 5) {
        ok = pfs3_truncate_file(&v, argv[3], strtoull(argv[4], NULL, 0), &e);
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
