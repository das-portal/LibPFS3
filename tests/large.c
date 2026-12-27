#define LARGE_TEST
#include "regression_callbacks.c"
#undef main
#include <sys/resource.h>

#define CHUNK 131072u
#define COUNT 4096u
static char original[CHUNK], actual[CHUNK];
static void pattern(unsigned i)
{
    uint32_t x=i+1;
    for (unsigned j=0;j<CHUNK;++j) {
        x=x*1664525u+1013904223u;
        original[j]=(char)(x>>24);
    }
}
static void start(void)
{
    memset(&fs,0,sizeof fs);
    CHECK(!pthread_mutex_init(&fs.mutex,NULL));
    test_context.private_data=&fs;
    CHECK(pfs3_image_open_rw(&fs.image,image_path,&error));
    CHECK(pfs3_volume_open(&fs.volume,&fs.image,&fs.options,&error));
}
int main(void)
{
    CHECK(mkdtemp(directory));
    snprintf(image_path,sizeof image_path,"%s/large.img",directory);
    CHECK(pfs3_lab_format(image_path,576ull<<20,"BIG",&error));
    start();
    struct fuse_file_info f={.flags=O_RDWR};
    CHECK(!fs_create("/big",0644,&f));
    for (unsigned i=0;i<COUNT;++i) {
        pattern(i);
        if (fs_write(NULL,original,CHUNK,i*CHUNK,&f)!=CHUNK) {
            fprintf(stderr,"large write failed at %u\n",i);return 1;
        }
        if (i==512) seed("/fragment","break contiguous allocation");
    }
    CHECK(!fs_rename("/big","/moved",0));
    for (unsigned j=0;j<64;j++) {
        unsigned i=(j*997u)%COUNT;
        CHECK(fs_write(NULL,"edit",4,i*CHUNK+510,&f)==4);
    }
    fail_write=true;
    CHECK(fs_write(NULL,"oops",4,300u<<20,&f)==-EIO);
    close_handle(&f);
    fs_destroy(&fs);
    start();
    CHECK(!fs_open("/moved",&f));
    for (unsigned i=0;i<COUNT;i++) {
        pattern(i);
        for(unsigned j=0;j<64;j++) if(i==(j*997u)%COUNT) memcpy(original+510,"edit",4);
        CHECK(fs_read(NULL,actual,CHUNK,i*CHUNK,&f)==CHUNK);
        CHECK(!memcmp(original,actual,CHUNK));
    }
    CHECK(pfs3_verify(&fs.volume,&error));
    CHECK(!fs_truncate(NULL,(500u<<20)+7,&f));
    CHECK(fs_write(NULL,"z",1,(500u<<20)+520,&f)==1);
    CHECK(fs_read(NULL,actual,514,(500u<<20)+7,&f)==514);
    for(int i=0;i<513;i++) CHECK(!actual[i]);
    CHECK(actual[513]=='z');
    close_handle(&f);
    CHECK(pfs3_verify(&fs.volume,&error));
    fs_destroy(&fs);
    CHECK(!unlink(image_path));strcat(image_path,".pfs3-undo");
    CHECK(!unlink(image_path));CHECK(!rmdir(directory));
    struct rusage ru; getrusage(RUSAGE_SELF,&ru);
    printf("PASS 512 MiB fragmented write, 64 edits, failed commit, reopen byte comparison, shrink and gap. Peak RSS %ld KiB\n",ru.ru_maxrss);
    return 0;
}
