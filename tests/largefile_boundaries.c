/* Exercise production callbacks and on-disk size extensions on a disposable
 * freshly formatted HDF. The caller creates/destroys the HDF. */
#define LARGE_TEST
#include "regression_callbacks.c"
#undef main
#define GIB UINT64_C(1073741824)
#define STEP (UINT64_C(32)*1024*1024)
static void start(const char *path)
{
    memset(&fs, 0, sizeof fs);
    CHECK(!pthread_mutex_init(&fs.mutex, NULL));
    test_context.private_data = &fs;
    CHECK(pfs3_image_open_rw(&fs.image, path, &error));
    CHECK(pfs3_volume_open(&fs.volume, &fs.image, &fs.options, &error));
    CHECK(pfs3_volume_write_supported(&fs.volume, &error));
}
static void ensure_size(struct fuse_file_info *f, uint64_t s)
{
    struct stat st;
    CHECK(!fs_getattr(NULL, &st, f));
    CHECK((uint64_t)st.st_size == s);
}
static void byte_at(struct fuse_file_info *f, uint64_t off, char expected)
{
    char c = 0;
    CHECK(fs_read(NULL, &c, 1, (off_t)off, f) == 1);
    CHECK(c == expected);
}
int main(int argc, char **argv)
{
    CHECK(argc == 3);
    bool large = !strcmp(argv[2], "large");
    start(argv[1]);
    CHECK(fs.volume.large_file == large);
    struct fuse_file_info f = {.flags=O_RDWR};
    CHECK(!fs_create("/Boundary",0644,&f));
    uint64_t target = large ? 4*GIB + 4097 : 4*GIB - 1;
    /* Bounded changes remain under the transaction budget. */
    for (uint64_t n=0; n<target;) {
        n = target-n < STEP ? target : n+STEP;
        int rc = fs_truncate(NULL, (off_t)n, &f);
        if (rc) { fprintf(stderr,"truncate at %" PRIu64 ": %d\n",n,rc); return 1; }
    }
    ensure_size(&f,target);
    CHECK(fs_write(NULL,"A",1,(off_t)(2*GIB-1),&f)==1);
    CHECK(fs_write(NULL,"B",1,(off_t)(2*GIB),&f)==1);
    CHECK(fs_write(NULL,"C",1,(off_t)(4*GIB-2),&f)==1);
    if (large) {
        CHECK(fs_write(NULL,"D",1,(off_t)(4*GIB),&f)==1);
        CHECK(fs_write(NULL,"E",1,(off_t)(target-1),&f)==1);
    } else {
        CHECK(fs_write(NULL,"X",1,(off_t)(4*GIB-1),&f)==-EFBIG);
        CHECK(fs_truncate(NULL,(off_t)(4*GIB),&f)==-EFBIG);
    }
    CHECK(!fs_rename("/Boundary","/Renamed",0));
    CHECK(!fs_setxattr("/Renamed","user.amiga.comment","boundary",8,0));
    close_handle(&f);
    CHECK(pfs3_verify(&fs.volume,&error));
    fs_destroy(&fs);
    start(argv[1]);
    f.flags=O_RDWR;
    CHECK(!fs_open("/Renamed",&f));
    ensure_size(&f,target);
    byte_at(&f,2*GIB-1,'A'); byte_at(&f,2*GIB,'B');
    byte_at(&f,4*GIB-2,'C'); byte_at(&f,1*GIB,0);
    if (large) { byte_at(&f,4*GIB,'D'); byte_at(&f,target-1,'E'); }
    CHECK(!fs_truncate(NULL,(off_t)(4*GIB-1),&f));
    ensure_size(&f,4*GIB-1);
    if (large) {
#ifdef PFS3_TEST_HOOKS
        fail_write = true;
        CHECK(fs_truncate(NULL,(off_t)(4*GIB+10),&f)!=0);
        ensure_size(&f,4*GIB-1);
        byte_at(&f,4*GIB-2,'C');
#endif
        CHECK(!fs_truncate(NULL,(off_t)(4*GIB+10),&f));
        ensure_size(&f,4*GIB+10);
        byte_at(&f,4*GIB,0);
    }
    close_handle(&f);
    CHECK(pfs3_verify(&fs.volume,&error));
    fs_destroy(&fs);
    printf("PASS %s file size boundary, reopen, rename, metadata and truncate\n",large?"PFS2":"PFS1");
    return 0;
}
