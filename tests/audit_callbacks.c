/* Tests the UNMODIFIED production callbacks, not a reimplementation. */
#define main fusepfs3_packaged_main
#include "../src/fusepfs3.c"
#undef main
static struct fuse_context audit_context;
struct fuse_context *fuse_get_context(void) { return &audit_context; }
int fuse_main(int n,char **v,const struct fuse_operations *o,void *p)
{ (void)n;(void)v;(void)o;(void)p; return 0; }
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"HARNESS ERROR line %d: %s\n",__LINE__,#x); exit(2); } } while(0)
static struct fusepfs3 fs;
static char image_path[4096];
static void begin(const char *label) {
 struct pfs3_error e={{0}};
 const char *dir=getenv("AMIOS_AUDIT_IMAGE_DIR");
 if (!dir) dir="/dev/shm";
 CHECK(snprintf(image_path,sizeof(image_path),"%s/libpfs3-audit-%ld-%s.img",dir,(long)getpid(),label) < (int)sizeof(image_path));
 CHECK(access(image_path,F_OK)!=0);
 CHECK(pfs3_lab_format(image_path,8u*1024u*1024u,"AUDIT",&e));
 memset(&fs,0,sizeof(fs)); fs.uid=getuid();fs.gid=getgid();
 CHECK(pthread_mutex_init(&fs.mutex,NULL)==0);
 CHECK(pfs3_image_open_rw(&fs.image,image_path,&e));
 CHECK(pfs3_volume_open(&fs.volume,&fs.image,&fs.options,&e));
 audit_context.private_data=&fs;
 printf("\nTEST %s\n",label);
}
static void end(void) { fs_destroy(&fs); CHECK(unlink(image_path)==0); }
static void seed(const char *path,const char *text) {
 struct pfs3_error e={{0}};
 CHECK(pfs3_write_file(&fs.volume,path,text,strlen(text),false,&e));
 CHECK(pfs3_sync(&fs.volume,&e));
}
static void dump(const char *path) {
 struct pfs3_error e={{0}}; uint8_t *b=NULL;size_t n=0;
 if(pfs3_read_file(&fs.volume,path,&b,&n,&e)) {
  printf("%s size=%zu data='%.*s'\n",path,n,(int)n,b?(char *)b:"");free(b);
 } else printf("%s ERROR: %s\n",path,e.message);
}
int main(void) {
 struct fuse_file_info a={.flags=O_RDWR},b={.flags=O_RDWR};
 struct stat st; int rc; char buf[32]={0};
 begin("two-open-writers"); seed("/file","AAAA");
 CHECK(fs_open("/file",&a)==0);CHECK(fs_open("/file",&b)==0);
 CHECK(fs_write("/file","X",1,0,&a)==1);CHECK(fs_write("/file","Y",1,1,&b)==1);
 CHECK(fs_flush("/file",&a)==0);CHECK(fs_flush("/file",&b)==0);
 printf("Expected combined changes: XYAA\n");dump("/file");
 CHECK(fs_release("/file",&a)==0);CHECK(fs_release("/file",&b)==0);end();
 begin("rename-open-dirty-file");seed("/old","AAAA");
 CHECK(fs_open("/old",&a)==0);CHECK(fs_write("/old","X",1,0,&a)==1);
 CHECK(fs_rename("/old","/new",0)==0);rc=fs_flush("/new",&a);
 printf("Expected /old absent, /new XAAA; flush_rc=%d\n",rc);dump("/old");dump("/new");
 CHECK(fs_release("/new",&a)==0);end();
 begin("rename-parent-open-file");CHECK(fs_mkdir("/before",0777)==0);seed("/before/file","AAAA");
 CHECK(fs_open("/before/file",&a)==0);CHECK(fs_write("/before/file","X",1,0,&a)==1);
 CHECK(fs_rename("/before","/after",0)==0);rc=fs_flush("/after/file",&a);
 printf("Expected /after/file XAAA; flush_rc=%d release_rc=%d\n",rc,fs_release("/after/file",&a));dump("/after/file");end();
 begin("rename-over-existing");seed("/temp","NEW");seed("/dest","OLD");
 rc=fs_rename("/temp","/dest",0);printf("Expected replace success; rename_rc=%d\n",rc);dump("/dest");end();
 begin("dirty-size-and-new-reader");CHECK(fs_create("/file",0666,&a)==0);
 CHECK(fs_write("/file","PAYLOAD",7,0,&a)==7);CHECK(fs_getattr("/file",&st,&a)==0);
 CHECK(fs_open("/file",&b)==0);rc=fs_read("/file",buf,sizeof(buf),0,&b);
 printf("After successful write(7): getattr_size=%lld second_handle_read=%d\n",(long long)st.st_size,rc);
 CHECK(fs_release("/file",&b)==0);CHECK(fs_release("/file",&a)==0);end();
 begin("append-callback");seed("/file","AAAA");a.flags=O_WRONLY|O_APPEND;
 CHECK(fs_open("/file",&a)==0);rc=fs_write("/file","X",1,0,&a);
 CHECK(rc==1);CHECK(fs_flush("/file",&a)==0);
 printf("O_APPEND callback at offset=0 should append with writeback cache disabled\n");dump("/file");
 CHECK(fs_release("/file",&a)==0);end();
 return 0;
}
