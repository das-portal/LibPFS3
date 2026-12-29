/* Test journal atomicity of the directory rewrite against a native indexed
 * fixture. The supplied fixture is opened exclusively read-only; only an
 * isolated test copy is ever modified. */
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#include "pfs3.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static struct pfs3_error error;
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"FAIL %s:%d: %s (%s)\n",__FILE__,__LINE__,#x,error.message); exit(1); } } while (0)
static unsigned count, target, crash;
static bool armed;
static char temp[] = "/tmp/pfs3-index-fault-XXXXXX";
static char path[256], journal[300];
static const char *entry, *checker;
static unsigned char *before, *after, *actual;
static size_t size;
time_t __wrap_time(time_t *out) { time_t t=(time_t)1791036000; if(out)*out=t; return t; }
int pfs3_test_hook(const char *event, uint64_t index)
{
    (void)event; (void)index;
    if (!armed) return 0;
    ++count;
    if (target && count == target) {
        if (crash) { kill(getpid(), SIGKILL); _exit(99); }
        return 1;
    }
    return 0;
}
static void read_all(const char *name, unsigned char *buf)
{
    FILE *f=fopen(name,"rb"); CHECK(f); CHECK(fread(buf,1,size,f)==size);
    CHECK(fgetc(f)==EOF); CHECK(!fclose(f));
}
static void reset(void)
{
    (void)unlink(path); (void)unlink(journal);
    FILE *f=fopen(path,"wb"); CHECK(f); CHECK(fwrite(before,1,size,f)==size);
    CHECK(!fclose(f));
    count=target=crash=0; armed=false;
}
static void open_image(struct pfs3_image *image, struct pfs3_volume *volume)
{
    struct pfs3_open_options opt={0};
    CHECK(pfs3_image_open_rw(image,path,&error));
    CHECK(pfs3_volume_open(volume,image,&opt,&error));
    CHECK(volume->root.options & PFS3_MODE_INDEXING);
}
static bool mutate(void)
{
    struct pfs3_image image={0}; struct pfs3_volume volume;
    open_image(&image,&volume); armed=true;
    bool ok=pfs3_set_comment(&volume,entry,"indexed transaction qualification",&error);
    armed=false; pfs3_image_close(&image); return ok;
}
static void verify(void)
{
    struct pfs3_image image={0}; struct pfs3_volume volume;
    armed=false; open_image(&image,&volume);
    CHECK(pfs3_verify(&volume,&error)); pfs3_image_close(&image);
    read_all(path,actual);
    CHECK(!memcmp(actual,before,size) || !memcmp(actual,after,size));
    int status; pid_t pid=fork(); CHECK(pid>=0);
    if(!pid) { FILE *null=freopen("/dev/null","w",stdout); (void)null;
        execl(checker,checker,"--partition","1",path,(char *)NULL); _exit(127); }
    CHECK(waitpid(pid,&status,0)==pid); CHECK(WIFEXITED(status)&&!WEXITSTATUS(status));
}
int main(int argc,char **argv)
{
    CHECK(argc==4); entry=argv[2]; checker=argv[3];
    struct stat st; CHECK(!stat(argv[1],&st));
    CHECK(S_ISREG(st.st_mode) && st.st_size>0 && st.st_size<=128*1024*1024);
    size=(size_t)st.st_size; before=malloc(size); after=malloc(size); actual=malloc(size);
    CHECK(before&&after&&actual); read_all(argv[1],before);
    CHECK(mkdtemp(temp)); snprintf(path,sizeof path,"%s/test.hdf",temp);
    snprintf(journal,sizeof journal,"%s.pfs3-undo",path);
    reset(); CHECK(mutate()); unsigned hooks=count; CHECK(hooks>0);
    read_all(path,after); CHECK(memcmp(before,after,size)); verify();
    for(unsigned i=1;i<=hooks;i++){
        reset(); target=i; CHECK(!mutate()); CHECK(count>=i); verify();
        reset(); target=i; crash=1;
        pid_t pid=fork(); int status; CHECK(pid>=0);
        if(!pid){ (void)mutate(); _exit(98); }
        CHECK(waitpid(pid,&status,0)==pid);
        CHECK(WIFSIGNALED(status)&&WTERMSIG(status)==SIGKILL); verify();
    }
    read_all(argv[1],actual); CHECK(!memcmp(actual,before,size));
    unlink(path); unlink(journal); rmdir(temp);
    free(before); free(after); free(actual);
    printf("PASS indexed native fixture: %u checkpoint failures and %u SIGKILL recoveries\n",hooks,hooks);
    return 0;
}
