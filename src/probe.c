#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L

#include "pfs3.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define ID_DBLK 0x4442u
#define ID_ABLK 0x4142u
#define ID_IBLK 0x4942u
#define ID_SBLK 0x5342u
#define ST_FILE (-3)
#define MAX_INDEX_SEQ 1000000u
#define MAX_CHAIN 1000000u

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(((uint16_t)p[0] << 8) | p[1]); }
static uint32_t rd32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
static void wr16(uint8_t *p, uint16_t v) { p[0]=(uint8_t)(v>>8); p[1]=(uint8_t)v; }
static void wr32(uint8_t *p, uint32_t v) { p[0]=(uint8_t)(v>>24); p[1]=(uint8_t)(v>>16); p[2]=(uint8_t)(v>>8); p[3]=(uint8_t)v; }

static bool io_abs(struct pfs3_image *im, uint64_t off, void *buf, size_t len, bool write,
                   struct pfs3_error *e)
{
    if (off > im->size_bytes || len > im->size_bytes - off) {
        snprintf(e->message, sizeof(e->message), "I/O outside image"); return false;
    }
    if (fseeko(im->fp, (off_t)off, SEEK_SET) != 0) {
        snprintf(e->message, sizeof(e->message), "seek failed: %s", strerror(errno)); return false;
    }
    if (write) {
        if (!im->writable || fwrite(buf,1,len,im->fp) != len) {
            snprintf(e->message, sizeof(e->message), "write failed: %s", strerror(errno)); return false;
        }
    } else if (fread(buf,1,len,im->fp) != len) {
        snprintf(e->message, sizeof(e->message), "read failed: %s", ferror(im->fp)?strerror(errno):"EOF"); return false;
    }
    return true;
}

static bool res_io(struct pfs3_volume *v, uint32_t block, uint8_t *buf, bool write,
                   struct pfs3_error *e)
{
    uint64_t rel=(uint64_t)block*v->fs_block_size;
    uint64_t len=v->reserved_block_size;
    if (rel > v->partition.size_bytes || len > v->partition.size_bytes-rel) {
        snprintf(e->message,sizeof(e->message),"reserved block outside partition"); return false;
    }
    return io_abs(v->image,v->partition.offset_bytes+rel,buf,(size_t)len,write,e);
}

static bool index_block_number(struct pfs3_volume *v, uint32_t seq, uint32_t *out,
                               struct pfs3_error *e)
{
    uint32_t superseq, superoff, sb;
    uint8_t *b;
    if (!v->super_index) {
        if (seq >= 99 || !(sb=v->small_index_blocks[seq])) return false;
        *out=sb; return true;
    }
    superseq=seq/v->indexes_per_block; superoff=seq%v->indexes_per_block;
    if (superseq >= 16 || !(sb=v->super_index_blocks[superseq])) return false;
    b=malloc(v->reserved_block_size); if(!b){snprintf(e->message,sizeof(e->message),"out of memory");return false;}
    if(!res_io(v,sb,b,false,e)){free(b);return false;}
    if(rd16(b)!=ID_SBLK || 12u+(uint64_t)superoff*4u+4u>v->reserved_block_size){free(b);return false;}
    *out=rd32(b+12u+superoff*4u); free(b); return *out!=0;
}

static bool locate_anode(struct pfs3_volume *v, uint32_t nr, uint32_t *ablock, size_t *off,
                         struct pfs3_error *e)
{
    uint32_t seq, ao, iseq, io, ib;
    uint8_t *b;
    if(v->split_anodes){seq=nr>>16;ao=nr&0xffffu;}else{seq=nr/v->anodes_per_block;ao=nr%v->anodes_per_block;}
    iseq=seq/v->indexes_per_block; io=seq%v->indexes_per_block;
    if(!index_block_number(v,iseq,&ib,e)) return false;
    b=malloc(v->reserved_block_size); if(!b) return false;
    if(!res_io(v,ib,b,false,e)){free(b);return false;}
    if(rd16(b)!=ID_IBLK || 12u+(uint64_t)io*4u+4u>v->reserved_block_size){free(b);return false;}
    *ablock=rd32(b+12u+io*4u); free(b); if(!*ablock)return false;
    *off=16u+(size_t)ao*12u; return *off+12u<=v->reserved_block_size;
}

static bool get_anode(struct pfs3_volume *v,uint32_t nr,uint32_t *cl,uint32_t *bn,uint32_t *next,
                      struct pfs3_error *e)
{
    uint32_t ab; size_t off; uint8_t *b;
    if(!locate_anode(v,nr,&ab,&off,e)) return false;
    b=malloc(v->reserved_block_size); if(!b)return false;
    if(!res_io(v,ab,b,false,e)){free(b);return false;}
    if(rd16(b)!=ID_ABLK){free(b);return false;}
    *cl=rd32(b+off);*bn=rd32(b+off+4);*next=rd32(b+off+8);free(b);return true;
}

static bool reserve_free_anode(struct pfs3_volume *v,uint32_t *nr,struct pfs3_error *e)
{
    uint32_t iseq;
    uint8_t *ib=malloc(v->reserved_block_size), *ab=malloc(v->reserved_block_size);
    if(!ib||!ab){free(ib);free(ab);snprintf(e->message,sizeof(e->message),"out of memory");return false;}
    for(iseq=0;iseq<MAX_INDEX_SEQ;++iseq){
        uint32_t ibn;
        if(!index_block_number(v,iseq,&ibn,e)) break;
        if(!res_io(v,ibn,ib,false,e) || rd16(ib)!=ID_IBLK) break;
        for(uint32_t io=0;io<v->indexes_per_block;++io){
            uint32_t abn=rd32(ib+12u+(size_t)io*4u);
            uint32_t seq=iseq*v->indexes_per_block+io;
            if(!abn) continue;
            if(!res_io(v,abn,ab,false,e) || rd16(ab)!=ID_ABLK) goto fail;
            for(uint32_t ao=0;ao<v->anodes_per_block;++ao){
                size_t off=16u+(size_t)ao*12u;
                uint32_t candidate=v->split_anodes ? ((seq<<16)|ao) : (seq*v->anodes_per_block+ao);
                if(candidate<=PFS3_ANODE_ROOTDIR) continue;
                if(rd32(ab+off)==0 && rd32(ab+off+4)==0 && rd32(ab+off+8)==0){
                    wr32(ab+off,0);wr32(ab+off+4,0xffffffffu);wr32(ab+off+8,0);
                    wr32(ab+4,v->root.datestamp+1u);
                    if(!res_io(v,abn,ab,true,e)) goto fail;
                    *nr=candidate;free(ib);free(ab);return true;
                }
            }
        }
    }
    snprintf(e->message,sizeof(e->message),"no free anode in existing allocated anode blocks");
fail: free(ib);free(ab);return false;
}

static void amiga_now(uint16_t *day,uint16_t *minute,uint16_t *tick)
{
    time_t now=time(NULL), epoch=(time_t)252460800, d=now>epoch?now-epoch:0;
    *day=(uint16_t)((uint64_t)d/86400u);d%=86400;*minute=(uint16_t)(d/60);*tick=(uint16_t)((d%60)*50);
}

static bool append_root_entry(struct pfs3_volume *v,const char *name,uint32_t anode,
                              struct pfs3_error *e)
{
    uint32_t cur=PFS3_ANODE_ROOTDIR, steps=0, last_block=0;
    uint8_t *b=malloc(v->reserved_block_size); size_t freepos=0;
    size_t nlen=strlen(name), esize=(20u+nlen)&~1u;
    if(v->dir_extension) esize+=2u;
    if(!b){snprintf(e->message,sizeof(e->message),"out of memory");return false;}
    while(cur){
        uint32_t cl,bn,next;
        if(++steps>MAX_CHAIN || !get_anode(v,cur,&cl,&bn,&next,e)) goto fail;
        if(!cl || bn==0xffffffffu){snprintf(e->message,sizeof(e->message),"invalid root directory anode");goto fail;}
        for(uint32_t i=0;i<cl;++i){
            size_t p=20;
            if(!res_io(v,bn+i,b,false,e) || rd16(b)!=ID_DBLK) goto fail;
            while(p<v->reserved_block_size && b[p]){
                uint8_t n=b[p]; if(n<20 || p+n>v->reserved_block_size){snprintf(e->message,sizeof(e->message),"invalid directory entry");goto fail;} p+=n;
            }
            if(p+esize+1u<v->reserved_block_size){last_block=bn+i;freepos=p;goto found;}
        }
        cur=next;
    }
    snprintf(e->message,sizeof(e->message),"no room in existing root directory blocks; probe refuses to allocate a new directory block");
    goto fail;
found:
    memset(b+freepos,0,esize+1u);
    b[freepos]=(uint8_t)esize;b[freepos+1]=(uint8_t)(int8_t)ST_FILE;
    wr32(b+freepos+2,anode);wr32(b+freepos+6,0);
    {uint16_t d,m,t;amiga_now(&d,&m,&t);wr16(b+freepos+10,d);wr16(b+freepos+12,m);wr16(b+freepos+14,t);}
    b[freepos+16]=0;b[freepos+17]=(uint8_t)nlen;memcpy(b+freepos+18,name,nlen);
    b[freepos+18+nlen]=0;
    if(v->dir_extension) wr16(b+freepos+esize-2,0);
    b[freepos+esize]=0;wr32(b+4,v->root.datestamp+1u);
    if(!res_io(v,last_block,b,true,e)) goto fail;
    free(b);return true;
fail:free(b);return false;
}

static bool copy_file(const char *src,const char *dst,char *err,size_t errsz)
{
    int in=-1,out=-1; char buf[1<<20]; ssize_t n; struct stat st;
    if(lstat(dst,&st)==0){snprintf(err,errsz,"destination already exists");return false;}
    in=open(src,O_RDONLY|O_CLOEXEC);if(in<0){snprintf(err,errsz,"open source: %s",strerror(errno));return false;}
    out=open(dst,O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC,0600);if(out<0){snprintf(err,errsz,"create destination: %s",strerror(errno));close(in);return false;}
    while((n=read(in,buf,sizeof(buf)))>0){char *p=buf;ssize_t left=n;while(left){ssize_t w=write(out,p,(size_t)left);if(w<0){snprintf(err,errsz,"copy write: %s",strerror(errno));goto bad;}left-=w;p+=w;}}
    if(n<0){snprintf(err,errsz,"copy read: %s",strerror(errno));goto bad;}
    if(fsync(out)!=0){snprintf(err,errsz,"fsync copy: %s",strerror(errno));goto bad;}
    close(in);close(out);return true;
bad:close(in);close(out);unlink(dst);return false;
}


struct verify_ctx {
    struct pfs3_volume *v;
    struct pfs3_error *e;
    uint32_t *seen;
    size_t count, cap;
    bool failed;
};
static bool seen_add(struct verify_ctx *c,uint32_t a){
    for(size_t i=0;i<c->count;++i) if(c->seen[i]==a) return false;
    if(c->count==c->cap){size_t nc=c->cap?c->cap*2:256;uint32_t *p=realloc(c->seen,nc*sizeof(*p));if(!p)return false;c->seen=p;c->cap=nc;}
    c->seen[c->count++]=a;return true;
}
static int verify_cb(const struct pfs3_dir_entry *de,void *ud){
    struct verify_ctx *c=ud;
    if(pfs3_type_is_directory(de->type)){
        if(!seen_add(c,de->anode)){snprintf(c->e->message,sizeof(c->e->message),"directory cycle/duplicate anode %" PRIu32,de->anode);c->failed=true;return -1;}
        if(!pfs3_list_directory(c->v,de->anode,verify_cb,c,c->e)){c->failed=true;return -1;}
    } else if(pfs3_type_is_file(de->type)){
        if(!pfs3_validate_file(c->v,de,c->e)){c->failed=true;return -1;}
    }
    return 0;
}
static bool traversal_verify(struct pfs3_volume *v,struct pfs3_error *e){
    struct verify_ctx c={0};c.v=v;c.e=e;
    if(!seen_add(&c,PFS3_ANODE_ROOTDIR)){snprintf(e->message,sizeof(e->message),"out of memory");return false;}
    bool ok=pfs3_list_directory(v,PFS3_ANODE_ROOTDIR,verify_cb,&c,e)&&!c.failed;
    free(c.seen);return ok;
}

struct find_ctx { const char *name; bool found; };
static int find_cb(const struct pfs3_dir_entry *de,void *ud){struct find_ctx *c=ud;if(strcasecmp(de->name,c->name)==0){c->found=true;return 1;}return 0;}

static void usage(void)
{
    puts("pfs3probe - first native PFS3 compatibility write probe\n\n"
         "Usage:\n"
         "  pfs3probe SOURCE.hdf DESTINATION.hdf TESTNAME [partition options]\n\n"
         "Options:\n"
         "  --partition N\n  --partition-name NAME\n  --raw\n\n"
         "The source is opened read-only. A new destination copy is created, one empty\n"
         "file is added to its root directory, and the destination is reopened and verified.\n"
         "This is experimental. Boot only the destination copy in Amiberry.");
}

int main(int argc,char **argv)
{
    struct pfs3_open_options opt={0}; const char *src,*dst,*name; int i;
    struct pfs3_image sim,dim; struct pfs3_volume sv,dv; struct pfs3_error e={{0}};
    struct pfs3_dir_entry de; bool root; struct find_ctx fc; char copyerr[256]; uint32_t anode;
    if(argc<4){usage();return 2;}src=argv[1];dst=argv[2];name=argv[3];
    if(!*name||strlen(name)>30||strchr(name,'/')||strchr(name,':')){fprintf(stderr,"error: TESTNAME must be 1..30 characters without / or :\n");return 2;}
    for(i=4;i<argc;++i){
        if(strcmp(argv[i],"--raw")==0)opt.raw=true;
        else if(strcmp(argv[i],"--partition")==0&&i+1<argc){opt.partition_set=true;opt.partition_index=(unsigned)strtoul(argv[++i],NULL,0);}
        else if(strcmp(argv[i],"--partition-name")==0&&i+1<argc){opt.partition_name_set=true;snprintf(opt.partition_name,sizeof(opt.partition_name),"%s",argv[++i]);}
        else{fprintf(stderr,"unknown/incomplete option: %s\n",argv[i]);return 2;}
    }
    if(!pfs3_image_open(&sim,src,&e)||!pfs3_volume_open(&sv,&sim,&opt,&e)){fprintf(stderr,"source open failed: %s\n",e.message);return 1;}
    if(sv.root.options & PFS3_MODE_INDEXING){fprintf(stderr,"write refused: pfs3probe does not support indexed directories\n");pfs3_image_close(&sim);return 1;}
    if(sv.large_file){fprintf(stderr,"write refused: pfs3probe raw directory writer does not support PFS2 large-file extensions\n");pfs3_image_close(&sim);return 1;}
    if(!traversal_verify(&sv,&e)){fprintf(stderr,"source verify failed: %s\n",e.message);pfs3_image_close(&sim);return 1;}
    if(pfs3_lookup_path(&sv,name,&de,&root,&e)){fprintf(stderr,"error: %s already exists in source root\n",name);pfs3_image_close(&sim);return 1;}
    pfs3_image_close(&sim);
    printf("PASS: source traversal verification\nCopying %s -> %s\n",src,dst);
    if(!copy_file(src,dst,copyerr,sizeof(copyerr))){fprintf(stderr,"copy failed: %s\n",copyerr);return 1;}
    if(!pfs3_image_open_rw(&dim,dst,&e)||!pfs3_volume_open(&dv,&dim,&opt,&e)){fprintf(stderr,"destination open failed: %s\n",e.message);unlink(dst);return 1;}
    if((dv.root.options & PFS3_MODE_INDEXING) || !pfs3_volume_write_supported(&dv,&e)){fprintf(stderr,"write refused: %s\n",e.message);pfs3_image_close(&dim);unlink(dst);return 1;}
    fc.name=name;fc.found=false;if(!pfs3_list_directory(&dv,PFS3_ANODE_ROOTDIR,find_cb,&fc,&e)){fprintf(stderr,"root scan failed: %s\n",e.message);goto rollback;}
    if(fc.found){fprintf(stderr,"name already exists in destination\n");goto rollback;}
    if(!reserve_free_anode(&dv,&anode,&e)){fprintf(stderr,"anode allocation failed: %s\n",e.message);goto rollback;}
    if(!append_root_entry(&dv,name,anode,&e)){fprintf(stderr,"directory update failed: %s\n",e.message);goto rollback;}
    if(fflush(dim.fp)!=0||fsync(fileno(dim.fp))!=0){fprintf(stderr,"sync failed: %s\n",strerror(errno));goto rollback;}
    pfs3_image_close(&dim);
    if(!pfs3_image_open(&dim,dst,&e)||!pfs3_volume_open(&dv,&dim,&opt,&e)){fprintf(stderr,"reopen failed: %s\n",e.message);goto rollback_closed;}
    if(!pfs3_lookup_path(&dv,name,&de,&root,&e)||root||!pfs3_type_is_file(de.type)||de.size!=0){fprintf(stderr,"created file lookup failed: %s\n",e.message);pfs3_image_close(&dim);goto rollback_closed;}
    if(!traversal_verify(&dv,&e)){fprintf(stderr,"post-write traversal verify failed: %s\n",e.message);pfs3_image_close(&dim);goto rollback_closed;}
    pfs3_image_close(&dim);
    printf("PASS: created empty root file '%s' using anode %" PRIu32 "\n",name,anode);
    printf("PASS: destination reopened and full traversal verification completed\n");
    printf("Source was never opened writable. Test only this copy in Amiberry:\n  %s\n",dst);
    return 0;
rollback:
    pfs3_image_close(&dim);
rollback_closed:
    unlink(dst);fprintf(stderr,"FAIL: destination copy removed; source was not modified\n");return 1;
}
