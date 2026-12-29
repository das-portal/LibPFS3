/* Regression tests compile the actual production callbacks. This shim build
 * is NOT a mount test; use mounted-regression.sh for the kernel/libfuse path. */
#define main fusepfs3_packaged_main
#include "../src/fusepfs3.c"
#undef main
#include <sys/wait.h>
static struct fuse_context test_context;
struct fuse_context *fuse_get_context(void) { return &test_context; }
int fuse_main(int n, char **v, const struct fuse_operations *o, void *p)
{ (void)n; (void)v; (void)o; (void)p; return 0; }
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"FAIL line %d: %s\n",__LINE__,#x); exit(1); } } while(0)
static struct fusepfs3 fs;
static struct pfs3_error error;
static char directory[] = "/tmp/libpfs3-callback-XXXXXX", image_path[1024];
static unsigned passed;
#ifdef PFS3_TEST_HOOKS
static bool fail_write;
int pfs3_test_hook(const char *event,uint64_t index)
{ (void)index; if(fail_write && !strcmp(event,"image_write")){fail_write=false;return 1;}return 0; }
#endif
static void note(const char *name) { ++passed; printf("PASS %s\n", name); }
static void seed(const char *path, const char *data)
{ CHECK(pfs3_write_file(&fs.volume,path,data,strlen(data),false,&error)); }
static void disk(const char *path,const char *expected)
{
    uint8_t *data = NULL; size_t n = 0;
    CHECK(pfs3_read_file(&fs.volume,path,&data,&n,&error));
    CHECK(n == strlen(expected) && !memcmp(data,expected,n)); free(data);
}
static void missing(const char *path)
{
    struct stat st; CHECK(fs_getattr(path,&st,NULL) == -ENOENT);
}
static void via_handle(struct fuse_file_info *fi,const char *expected)
{
    char buffer[128]; int n=fs_read(NULL,buffer,sizeof(buffer),0,fi);
    CHECK(n == (int)strlen(expected)); CHECK(!memcmp(buffer,expected,(size_t)n));
}
static void close_handle(struct fuse_file_info *fi)
{ CHECK(fs_flush(NULL,fi)==0); CHECK(fs_release(NULL,fi)==0); }
struct worker { struct fuse_file_info *fi; size_t slot; };
static void *write_worker(void *p)
{
    struct worker *w=p;
    for(unsigned i=0;i<40;++i) {
        char c=(char)('a' + (int)(i%26));
        CHECK(fs_write(NULL,&c,1,(off_t)w->slot,w->fi)==1);
    }
    return NULL;
}
#ifdef LARGE_TEST
#define main small_regression_main
#endif
static int find_dir(void *out, const char *name, const struct stat *st,
                    off_t offset, enum fuse_fill_dir_flags flags)
{
    (void)st; (void)offset; (void)flags;
    if (strcmp(name, "dir") == 0) *(bool *)out = true;
    return 0;
}

int main(void)
{
    struct fuse_file_info a={.flags=O_RDWR},b={.flags=O_RDWR},c={.flags=O_RDWR};
    struct stat st;
    struct fuse_conn_info conn={.want=FUSE_CAP_WRITEBACK_CACHE};
    struct fuse_config config={0};
    CHECK(mkdtemp(directory)!=NULL);
    CHECK(snprintf(image_path,sizeof(image_path),"%s/disk.img",directory)<(int)sizeof(image_path));
    CHECK(pfs3_lab_format(image_path,8u*1024u*1024u,"CALLBACKS",&error));
    memset(&fs,0,sizeof(fs)); CHECK(pthread_mutex_init(&fs.mutex,NULL)==0);
    fs.uid=getuid();fs.gid=getgid();test_context.private_data=&fs;
    CHECK(pfs3_image_open_rw(&fs.image,image_path,&error));
    CHECK(pfs3_volume_open(&fs.volume,&fs.image,&fs.options,&error));
    CHECK(fs_init(&conn,&config)==&fs); CHECK(!(conn.want & FUSE_CAP_WRITEBACK_CACHE));
    CHECK(config.nullpath_ok && config.hard_remove && config.direct_io);
    note("explicit cache/handle configuration");

    CHECK(fs_mkdir("/dir",0755)==0);
    struct fuse_file_info dh = {0};
    bool seen = false;
    CHECK(fs_opendir("/", &dh)==0);
    CHECK(fs_readdir(NULL, &seen, find_dir, 0, &dh, 0)==0 && seen);
    CHECK(fs_releasedir(NULL, &dh)==0);
    puts("PASS directory handle listing with null path");
    seed("/victim","original");
    seed("/source","source");
    const char *bad="/dir/foreign:victim";
    struct fuse_file_info truncating={.flags=O_WRONLY|O_TRUNC};
    CHECK(fs_open(bad,&truncating)==-EINVAL && !truncating.fh);
    CHECK(fs_create(bad,0644,&truncating)==-EINVAL && !truncating.fh);
    CHECK(fs_getattr("/CALLBACKS:victim",&st,NULL)==-EINVAL);
    CHECK(fs_truncate(bad,0,NULL)==-EINVAL);
    CHECK(fs_rename(bad,"/target",0)==-EINVAL);
    CHECK(fs_rename("/source",bad,0)==-EINVAL);
    CHECK(fs_mkdir("/dir/:newdir",0755)==-EINVAL);
    CHECK(fs_chmod(bad,0,NULL)==-EINVAL);
    CHECK(fs_setxattr(bad,"user.amiga.comment","oops",4,0)==-EINVAL);
    CHECK(fs_unlink(bad)==-EINVAL);
    CHECK(fs_rmdir("/x:dir")==-EINVAL);
    struct pfs3_dir_entry entry;
    bool root=false;
    CHECK(!pfs3_lookup_path(&fs.volume,bad,&entry,&root,&error));
    CHECK(!pfs3_truncate_file(&fs.volume,bad,0,&error));
    CHECK(!pfs3_write_file(&fs.volume,"dir/x:victim","oops",4,true,&error));
    CHECK(!pfs3_remove_object(&fs.volume,"other:victim",false,&error));
    CHECK(!pfs3_remove_object(&fs.volume,"CALLBACKS::victim",false,&error));
    disk("callbacks:victim","original");disk(":victim","original");
    disk("/victim","original");disk("/source","source");missing("/newdir");
    CHECK(!fs_unlink("/victim") && !fs_unlink("/source") && !fs_rmdir("/dir"));
    note("colon paths rejected without changing root files or metadata");

    seed("/file","AAAA");CHECK(fs_open("/file",&a)==0);CHECK(fs_open("/FILE",&b)==0);
    CHECK(handle_of(&a)->node==handle_of(&b)->node);
    CHECK(fs_write(NULL,"X",1,0,&a)==1);CHECK(fs_write(NULL,"Y",1,1,&b)==1);
    CHECK(fs_flush(NULL,&a)==0);CHECK(fs_flush(NULL,&b)==0);disk("/file","XYAA");
    via_handle(&a,"XYAA");via_handle(&b,"XYAA");note("two writers and case aliases share one object");
    CHECK(fs_write(NULL,"",0,10000,&a)==0);CHECK(fs_getattr(NULL,&st,&a)==0 && st.st_size==4);
    note("zero-byte write does not extend a file");
    CHECK(fs_rename("/file","/new",0)==0);missing("/file");
    CHECK(fs_write("/ignored-old-name","Z",1,2,&a)==1);disk("/new","XYZA");
    note("rename retains open object, not cached original pathname");
    close_handle(&a);close_handle(&b);

    CHECK(fs_mkdir("/before",0777)==0);CHECK(fs_mkdir("/before/deep",0777)==0);
    CHECK(fs_mkdir("/before2",0777)==0);seed("/before/deep/f","OLD");seed("/before2/f","NO");
    CHECK(fs_open("/BEFORE/deep/f",&a)==0);CHECK(fs_open("/before2/f",&b)==0);
    CHECK(fs_rename("/before","/after",0)==0);
    CHECK(fs_write(NULL,"N",1,0,&a)==1);CHECK(fs_write(NULL,"S",1,1,&b)==1);
    disk("/after/deep/f","NLD");disk("/before2/f","NS");missing("/before");
    note("ancestor rename updates descendants without touching similar prefixes");
    close_handle(&a);close_handle(&b);

    seed("/tmp","NEW");seed("/dest","OLD");CHECK(fs_open("/tmp",&a)==0);CHECK(fs_open("/dest",&b)==0);
    CHECK(fs_rename("/tmp","/dest",0)==0);missing("/tmp");disk("/dest","NEW");
    via_handle(&b,"OLD");CHECK(fs_getattr(NULL,&st,&b)==0 && st.st_nlink==0);
    CHECK(fs_write(NULL,"X",1,0,&b)==1);via_handle(&b,"XLD");disk("/dest","NEW");
    CHECK(fs_write(NULL,"!",1,2,&a)==1);disk("/dest","NE!");
    note("replace-by-rename retains separate overwritten open object");close_handle(&a);close_handle(&b);

    seed("/unlink","AAA");CHECK(fs_open("/unlink",&a)==0);CHECK(fs_unlink("/unlink")==0);missing("/unlink");
    seed("/unlink","BBB");CHECK(fs_open("/unlink",&b)==0);
    CHECK(fs_write(NULL,"Z",1,0,&a)==1);via_handle(&a,"ZAA");via_handle(&b,"BBB");
    CHECK(fs_truncate(NULL,1,&a)==0);via_handle(&a,"Z");disk("/unlink","BBB");
    CHECK(fs_chmod(NULL,0444,&a)==0);CHECK(fs_getattr(NULL,&st,&a)==0 && st.st_size==1 && st.st_nlink==0);
    note("unlink/recreate and anode reuse cannot resurrect old data");close_handle(&a);close_handle(&b);

    a.flags=b.flags=O_RDWR|O_APPEND;seed("/append","A");CHECK(fs_open("/append",&a)==0);CHECK(fs_open("/append",&b)==0);
    CHECK(fs_write(NULL,"B",1,0,&a)==1);CHECK(fs_write(NULL,"C",1,0,&b)==1);disk("/append","ABC");
    note("append at current shared end, not supplied offset");close_handle(&a);close_handle(&b);
    a.flags=b.flags=O_RDWR;
    CHECK(fs_open("/append",&a)==0);CHECK(fs_truncate("/append",1,NULL)==0);via_handle(&a,"A");
    b.flags=O_RDWR|O_TRUNC;CHECK(fs_open("/append",&b)==0);via_handle(&a,"");
    CHECK(fs_write(NULL,"TEST",4,0,&b)==4);CHECK(fs_getattr("/append",&st,NULL)==0 && st.st_size==4);
    CHECK(fs_open("/append",&c)==0);via_handle(&c,"TEST");
    note("truncate and immediate size/data visibility across handles");close_handle(&a);close_handle(&b);close_handle(&c);
    b.flags=O_RDWR;

    CHECK(fs_rename("/new","/dest",1)==-EEXIST);disk("/new","XYZA");disk("/dest","NE!");
    CHECK(fs_rename("/new","/dest",2)==-EOPNOTSUPP);
    CHECK(fs_rename("/new","/new",0)==0);CHECK(fs_rename("/new","/NEW",0)==0);disk("/NEW","XYZA");
    note("noreplace, same-path and case-only rename; exchange explicitly unsupported");
    CHECK(fs_mkdir("/empty",0777)==0);CHECK(fs_rename("/NEW","/empty",0)==-EISDIR);
    CHECK(fs_rename("/empty","/dest",0)==-ENOTDIR);
    CHECK(fs_rename("/empty","/after",0)==-ENOTEMPTY);
    CHECK(fs_rename("/after","/after/deep/child",0)==-EINVAL);
    CHECK(fs_mkdir("/empty2",0777)==0);CHECK(fs_rename("/empty","/empty2",0)==0);missing("/empty");
    note("directory replacement, type checks and descendant refusal");

    a.flags=O_RDONLY;CHECK(fs_open("/dest",&a)==0);
    CHECK(fs_write(NULL,"x",1,0,&a)==-EBADF);CHECK(fs_truncate(NULL,0,&a)==-EBADF);close_handle(&a);
    a.flags=O_WRONLY;CHECK(fs_open("/dest",&a)==0);char buffer[4];CHECK(fs_read(NULL,buffer,4,0,&a)==-EBADF);close_handle(&a);
    a.flags=O_RDWR;CHECK(fs_open("/dest",&a)==0);
    CHECK(fs_write(NULL,"x",1,-1,&a)==-EBADF);CHECK(fs_truncate(NULL,-1,&a)==-EINVAL);
    CHECK(fs_write(NULL,"x",1,(off_t)pfs3_file_size_limit(&fs.volume),&a)==-EFBIG);close_handle(&a);
    note("access mode, negative offset and buffer limits");

    seed("/threads","AAAA");pthread_t threads[4];struct worker workers[4];struct fuse_file_info handles[4];
    for(size_t i=0;i<4;++i){memset(&handles[i],0,sizeof(handles[i]));handles[i].flags=O_RDWR;CHECK(fs_open("/threads",&handles[i])==0);workers[i].fi=&handles[i];workers[i].slot=i;}
    for(size_t i=0;i<4;++i)CHECK(pthread_create(&threads[i],NULL,write_worker,&workers[i])==0);
    for(size_t i=0;i<4;++i)CHECK(pthread_join(threads[i],NULL)==0);
    disk("/threads","nnnn");for(size_t i=0;i<4;++i)close_handle(&handles[i]);
    note("160 interleaved threaded disjoint writes retain all final bytes");
#ifdef PFS3_TEST_HOOKS
    seed("/failure","OLD");a.flags=O_RDWR;CHECK(fs_open("/failure",&a)==0);
    fail_write=true;CHECK(fs_write(NULL,"NEW",3,0,&a)==-EIO);CHECK(!fail_write);
    via_handle(&a,"OLD");disk("/failure","OLD");close_handle(&a);disk("/failure","OLD");
    note("failed callback save returns EIO immediately; cache unchanged; close cannot discard a pending save");
#endif
    fs.read_only=true;CHECK(fs_open("/dest",&a)==-EROFS);CHECK(fs_mkdir("/readonly",0777)==-EROFS);
    CHECK(fs_unlink("/dest")==-EROFS);CHECK(fs_rename("/dest","/bad",0)==-EROFS);fs.read_only=false;
    note("read-only adapter refuses mutation");
    CHECK(pfs3_verify(&fs.volume,&error));CHECK(fs.files==NULL);
    fs_destroy(&fs);
    struct pfs3_image image={0};struct pfs3_volume volume;struct pfs3_open_options opt={0};
    CHECK(pfs3_image_open(&image,image_path,&error));CHECK(pfs3_volume_open(&volume,&image,&opt,&error));CHECK(pfs3_verify(&volume,&error));pfs3_image_close(&image);
    note("no cache leaks; structural verification after close/reopen");
    CHECK(unlink(image_path)==0);strcat(image_path,".pfs3-undo");CHECK(unlink(image_path)==0);CHECK(rmdir(directory)==0);
    printf("PASS %u callback groups (no real FUSE mount claimed)\n",passed);
    return 0;
}
