#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#include "pfs3.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"FAIL %s:%d %s (%s)\n",__FILE__,__LINE__,#x,error.message); exit(1); } } while(0)
#define SZ (8u*1024u*1024u)
static struct pfs3_error error;
static bool armed, hit, half_pending;
static unsigned count, target, mode, physical_count, physical_target, physical_mode;
static char events[1024][32];
static char work[]="/dev/shm/libpfs3-faults-XXXXXX", path[1024], journal[1100];
static uint8_t *before, *after;
static unsigned total, old_count, new_count, recovery_count, independent_count;
static const char *independent;
/* Fixed clock makes the full-image pre/post oracle deterministic. */
time_t __wrap_time(time_t *out) { time_t t=(time_t)1791036000; if(out)*out=t;return t; }
int pfs3_test_hook(const char *event,uint64_t index)
{
    (void)index;
    if (!armed) return 0;
    if (count<1024) snprintf(events[count],sizeof(events[count]),"%s",event);
    ++count;
    if (mode==3 && (!strcmp(event,"image_write") || !strcmp(event,"undo_write"))) {
        hit=true;return 1;
    }
    if (mode==4 && (!strcmp(event,"image_fsync") || !strcmp(event,"undo_fsync"))) {
        hit=true;return 1;
    }
    if (mode==5 && !strcmp(event,"undo_write") && index==1) { kill(getpid(),SIGKILL);_exit(99); }
    if (target && count==target) {
        hit=true;
        if (mode==2) { kill(getpid(),SIGKILL);_exit(99); }
        return 1;
    }
    return 0;
}
ssize_t __real_pwrite64(int,const void *,size_t,off_t);
ssize_t __wrap_pwrite64(int fd,const void *data,size_t size,off_t offset)
{
    if (armed) {
        ++physical_count;
        if (half_pending) { half_pending=false;hit=true;errno=EIO;return -1; }
        if (physical_target && physical_count==physical_target) {
            hit=true;
            if(physical_mode==2) {errno=EIO;return 0;}
            if(physical_mode==3) {errno=EINTR;return -1;}
            half_pending=true;
            return __real_pwrite64(fd,data,size>1?size/2:1,offset);
        }
    }
    return __real_pwrite64(fd,data,size,offset);
}
static void whole_read(const char *name,uint8_t *buffer)
{
    FILE *f=fopen(name,"rb");CHECK(f);CHECK(fread(buffer,1,SZ,f)==SZ);CHECK(fgetc(f)==EOF);CHECK(fclose(f)==0);
}
static void write_bytes(const char *name,const void *buf,size_t size)
{
    int fd=open(name,O_WRONLY|O_CREAT|O_TRUNC,0600);CHECK(fd>=0);
    const uint8_t *p=buf;
    while(size){ssize_t n=write(fd,p,size);CHECK(n>0);p+=(size_t)n;size-=(size_t)n;}
    CHECK(fsync(fd)==0);CHECK(close(fd)==0);
}
static void reset_image(void)
{
    (void)unlink(path);(void)unlink(journal);
    write_bytes(path,before,SZ);
    armed=hit=half_pending=false;count=target=mode=physical_count=physical_target=physical_mode=0;
}
static void open_volume(struct pfs3_image *image,struct pfs3_volume *v)
{
    struct pfs3_open_options opt={0};
    CHECK(pfs3_image_open_rw(image,path,&error));
    if(image->recovered)++recovery_count;
    CHECK(pfs3_volume_open(v,image,&opt,&error));
}
static bool operation(unsigned op,struct pfs3_volume *v)
{
    uint8_t payload[4096];memset(payload,0xA7,sizeof(payload));
    switch(op) {
    case 0:return pfs3_write_file(v,"/a/f",payload,sizeof(payload),true,&error);
    case 1:return pfs3_rename_object(v,"/a/f","/b/m",&error);
    case 2:return pfs3_rename_replace(v,"/tmp","/a/f",true,&error);
    case 3:return pfs3_make_directory(v,"/a/new",&error);
    case 4:return pfs3_remove_object(v,"/a/f",false,&error);
    case 5:return pfs3_remove_object(v,"/a",true,&error);
    case 6:return pfs3_append_file(v,"/a/f",payload,512,&error);
    case 7:return pfs3_truncate_file(v,"/a/f",4096,&error);
    case 8:return pfs3_set_comment(v,"/a/f","transaction-tested comment",&error);
    case 9:return pfs3_set_protection(v,"/a/f",0x5a,&error);
    case 10:return pfs3_rename_object(v,"/a","/b/a",&error);
    case 11:return pfs3_write_range(v,"/a/f",3,payload,513,&error);
    case 12:return pfs3_write_range(v,"/a/f",4097,payload,5,&error);
    case 13:return pfs3_truncate_file(v,"/a/f",0,&error);
    default:return false;
    }
}
static void independent_check(void)
{
    int status;
    if(!independent)return;
    pid_t pid=fork();CHECK(pid>=0);
    if(!pid){int fd=open("/dev/null",O_WRONLY);if(fd>=0){dup2(fd,STDOUT_FILENO);close(fd);}execl(independent,independent,"--raw",path,(char*)NULL);_exit(127);}
    CHECK(waitpid(pid,&status,0)==pid);if(!WIFEXITED(status)||WEXITSTATUS(status)!=0){fprintf(stderr,"independent checker failed: path=%s status=%d\n",independent,status);exit(1);}++independent_count;
}
static void verify_oracle(bool allow_new)
{
    struct pfs3_image image={0},ro={0};struct pfs3_volume v;struct stat st;
    armed=false;
    if(stat(journal,&st)==0 && st.st_size>0) {
        CHECK(!pfs3_image_open(&ro,path,&error)); /* never expose an unrecovered image */
        CHECK(strstr(error.message,"recovery"));
    }
    open_volume(&image,&v);CHECK(pfs3_verify(&v,&error));pfs3_image_close(&image);
    FILE *f=fopen(path,"rb");CHECK(f);uint8_t buf[8192];size_t pos=0;bool old=true,new=true;
    while(pos<SZ){size_t n=fread(buf,1,sizeof(buf),f);CHECK(n>0);if(memcmp(buf,before+pos,n))old=false;if(memcmp(buf,after+pos,n))new=false;pos+=n;}
    CHECK(fclose(f)==0);CHECK(old || (allow_new && new));
    if(old)++old_count;else ++new_count;
    independent_check();++total;
}
static void syscall_case(unsigned op,unsigned which,unsigned pmode)
{
    struct pfs3_image image={0};struct pfs3_volume v;
    reset_image();open_volume(&image,&v);
    armed=true;physical_target=which;physical_mode=pmode;
    bool ok=operation(op,&v);armed=false;
    CHECK(hit);CHECK(ok == (pmode==3));
    pfs3_image_close(&image);verify_oracle(pmode==3);
}
static void crash_case(unsigned op,unsigned which)
{
    int status;reset_image();pid_t child=fork();CHECK(child>=0);
    if(!child){struct pfs3_image image={0};struct pfs3_volume v;open_volume(&image,&v);armed=true;target=which;mode=2;(void)operation(op,&v);_exit(98);}
    CHECK(waitpid(child,&status,0)==child);CHECK(WIFSIGNALED(status)&&WTERMSIG(status)==SIGKILL);
    verify_oracle(true);
}
static void leave_pending(unsigned op,unsigned which)
{
    int status;reset_image();pid_t child=fork();CHECK(child>=0);
    if(!child){struct pfs3_image image={0};struct pfs3_volume v;open_volume(&image,&v);armed=true;target=which;mode=2;(void)operation(op,&v);_exit(98);}
    CHECK(waitpid(child,&status,0)==child);CHECK(WIFSIGNALED(status));
}
int main(void)
{
    struct pfs3_image image={0};struct pfs3_volume v;
    independent=getenv("PFS3_INDEPENDENT_CHECKER");
    CHECK(mkdtemp(work));snprintf(path,sizeof(path),"%s/disk.img",work);snprintf(journal,sizeof(journal),"%s.pfs3-undo",path);
    before=malloc(SZ);after=malloc(SZ);CHECK(before&&after);
    CHECK(pfs3_lab_format(path,SZ,"FAULTS",&error));open_volume(&image,&v);
    CHECK(pfs3_make_directory(&v,"/a",&error));CHECK(pfs3_make_directory(&v,"/b",&error));
    CHECK(pfs3_write_file(&v,"/a/f","ORIGINAL",8,false,&error));CHECK(pfs3_write_file(&v,"/tmp","NEW",3,false,&error));
    pfs3_image_close(&image);whole_read(path,before);
    for(unsigned op=0;op<14;++op){
        reset_image();open_volume(&image,&v);armed=true;CHECK(operation(op,&v));armed=false;
        unsigned hooks=count,writes=physical_count;CHECK(hooks>0 && writes>0);char saved[1024][32];memcpy(saved,events,sizeof(saved));
        pfs3_image_close(&image);whole_read(path,after);CHECK(memcmp(before,after,SZ));
        for(unsigned n=1;n<=hooks;++n){
            reset_image();open_volume(&image,&v);armed=true;target=n;mode=1;
            CHECK(!operation(op,&v));armed=false;CHECK(hit);
            if(image.poisoned)CHECK(!pfs3_make_directory(&v,"/must-not-write",&error));
            pfs3_image_close(&image);
            verify_oracle(!strcmp(saved[n-1],"clear_fsync"));
            crash_case(op,n);
        }
        for(unsigned n=1;n<=writes;++n){syscall_case(op,n,1);syscall_case(op,n,2);syscall_case(op,n,3);}
        for(unsigned m=3;m<=4;++m){reset_image();open_volume(&image,&v);armed=true;mode=m;CHECK(!operation(op,&v));armed=false;CHECK(hit);CHECK(image.poisoned);CHECK(!pfs3_write_file(&v,"/blocked","X",1,false,&error));pfs3_image_close(&image);verify_oracle(false);}
        printf("PASS op=%u all %u checkpoint failures + %u SIGKILLs + %u partial/zero/EINTR syscall cases + persistent failures\n",op,hooks,hooks,writes*3u);fflush(stdout);
        if(op==0){
            unsigned image_point=0;for(unsigned n=0;n<hooks;++n)if(!strcmp(saved[n],"image_write")){image_point=n+2;break;}
            CHECK(image_point && image_point<=hooks);
            leave_pending(op,image_point);
            pid_t child=fork();int status;CHECK(child>=0);
            if(!child){armed=true;mode=5;(void)pfs3_image_open_rw(&image,path,&error);_exit(98);}
            CHECK(waitpid(child,&status,0)==child);CHECK(WIFSIGNALED(status));verify_oracle(false);
            printf("PASS interrupted recovery is idempotent\n");
            /* Validate-before-replay: header corruption, truncation and a payload
             * bit flip must each refuse without changing the partial image. */
            leave_pending(op,image_point);
            struct stat st;CHECK(stat(journal,&st)==0 && st.st_size>128);
            size_t js=(size_t)st.st_size;uint8_t *j=malloc(js),*mid=malloc(SZ),*check=malloc(SZ);CHECK(j&&mid&&check);
            FILE *f=fopen(journal,"rb");CHECK(f && fread(j,1,js,f)==js);CHECK(fclose(f)==0);whole_read(path,mid);
            for(unsigned bad=0;bad<4;++bad){
                if(bad==0){j[0]^=1;write_bytes(journal,j,js);j[0]^=1;}
                if(bad==1)write_bytes(journal,j,63);
                if(bad==2){j[js-1]^=1;write_bytes(journal,j,js);j[js-1]^=1;}
                if(bad==3){j[16]^=1;write_bytes(journal,j,js);j[16]^=1;}
                CHECK(!pfs3_image_open_rw(&image,path,&error));whole_read(path,check);CHECK(!memcmp(mid,check,SZ));
            }
            write_bytes(journal,j,js);free(j);free(mid);free(check);verify_oracle(false);
            printf("PASS corrupt/truncated/wrong-identity journals fail closed without replaying bytes\n");
        }
    }
    (void)unlink(path);(void)unlink(journal);
    /* Interrupted pre-publication journals are safe orphans; this disposable
     * test workspace may contain them. Remove only our own directory entries. */
    printf("PASS total=%u old=%u new=%u automatic_recoveries=%u independent_checks=%u\n",total,old_count,new_count,recovery_count,independent_count);
    printf("Disposable test workspace: %s\n",work);
    free(before);free(after);return 0;
}
