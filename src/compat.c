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
#define ID_BMBLK 0x424du
#define ID_BMIBLK 0x4d49u
#define ST_FILE (-3)
#define ROOT_BLOCK 2u
#define MAX_CHAIN 1000000u

static uint16_t rd16(const uint8_t *p){return (uint16_t)(((uint16_t)p[0]<<8)|p[1]);}
static uint32_t rd32(const uint8_t *p){return ((uint32_t)p[0]<<24)|((uint32_t)p[1]<<16)|((uint32_t)p[2]<<8)|p[3];}
static void wr16(uint8_t *p,uint16_t v){p[0]=(uint8_t)(v>>8);p[1]=(uint8_t)v;}
static void wr32(uint8_t *p,uint32_t v){p[0]=(uint8_t)(v>>24);p[1]=(uint8_t)(v>>16);p[2]=(uint8_t)(v>>8);p[3]=(uint8_t)v;}

static bool io_abs(struct pfs3_image *im,uint64_t off,void *buf,size_t len,bool write,struct pfs3_error *e){
    if(off>im->size_bytes||len>im->size_bytes-off){snprintf(e->message,sizeof(e->message),"I/O outside image");return false;}
    if(fseeko(im->fp,(off_t)off,SEEK_SET)!=0){snprintf(e->message,sizeof(e->message),"seek: %s",strerror(errno));return false;}
    if(write){if(!im->writable||fwrite(buf,1,len,im->fp)!=len){snprintf(e->message,sizeof(e->message),"write: %s",strerror(errno));return false;}}
    else if(fread(buf,1,len,im->fp)!=len){snprintf(e->message,sizeof(e->message),"read: %s",ferror(im->fp)?strerror(errno):"EOF");return false;}
    return true;
}
static bool fs_io(struct pfs3_volume *v,uint32_t block,uint8_t *buf,bool write,struct pfs3_error *e){
    return io_abs(v->image,v->partition.offset_bytes+(uint64_t)block*v->fs_block_size,buf,v->fs_block_size,write,e);
}
static bool res_io(struct pfs3_volume *v,uint32_t block,uint8_t *buf,bool write,struct pfs3_error *e){
    return io_abs(v->image,v->partition.offset_bytes+(uint64_t)block*v->fs_block_size,buf,v->reserved_block_size,write,e);
}
static bool root_io(struct pfs3_volume *v,uint8_t *buf,bool write,struct pfs3_error *e){return res_io(v,ROOT_BLOCK,buf,write,e);}

static bool index_block_number(struct pfs3_volume *v,uint32_t seq,uint32_t *out,struct pfs3_error *e){
    if(!v->super_index){if(seq>=99||!v->small_index_blocks[seq])return false;*out=v->small_index_blocks[seq];return true;}
    uint32_t ss=seq/v->indexes_per_block,so=seq%v->indexes_per_block,sb;uint8_t *b;
    if(ss>=16||!(sb=v->super_index_blocks[ss])) return false;
    b=malloc(v->reserved_block_size);
    if(!b) return false;
    if(!res_io(v,sb,b,false,e)||rd16(b)!=ID_SBLK||12u+(uint64_t)so*4u+4u>v->reserved_block_size){free(b);return false;}
    *out=rd32(b+12u+so*4u);free(b);return *out!=0;
}
static bool locate_anode(struct pfs3_volume *v,uint32_t nr,uint32_t *ab,size_t *off,struct pfs3_error *e){
    uint32_t seq,ao,iseq,io,ib;uint8_t *b;
    if(v->split_anodes){seq=nr>>16;ao=nr&0xffffu;}else{seq=nr/v->anodes_per_block;ao=nr%v->anodes_per_block;}
    iseq=seq/v->indexes_per_block;io=seq%v->indexes_per_block;if(!index_block_number(v,iseq,&ib,e))return false;
    b=malloc(v->reserved_block_size);if(!b)return false;if(!res_io(v,ib,b,false,e)||rd16(b)!=ID_IBLK){free(b);return false;}
    *ab=rd32(b+12u+(size_t)io*4u);free(b);if(!*ab)return false;*off=16u+(size_t)ao*12u;return *off+12u<=v->reserved_block_size;
}
static bool set_anode(struct pfs3_volume *v,uint32_t nr,uint32_t cl,uint32_t bn,uint32_t next,struct pfs3_error *e){
    uint32_t ab;size_t off;uint8_t *b;if(!locate_anode(v,nr,&ab,&off,e))return false;b=malloc(v->reserved_block_size);if(!b)return false;
    if(!res_io(v,ab,b,false,e)||rd16(b)!=ID_ABLK){free(b);return false;}wr32(b+off,cl);wr32(b+off+4,bn);wr32(b+off+8,next);wr32(b+4,v->root.datestamp+1u);
    bool ok=res_io(v,ab,b,true,e);free(b);return ok;
}
static bool get_anode(struct pfs3_volume *v,uint32_t nr,uint32_t *cl,uint32_t *bn,uint32_t *next,struct pfs3_error *e){
    uint32_t ab;size_t off;uint8_t *b;if(!locate_anode(v,nr,&ab,&off,e))return false;b=malloc(v->reserved_block_size);if(!b)return false;
    if(!res_io(v,ab,b,false,e)||rd16(b)!=ID_ABLK){free(b);return false;}*cl=rd32(b+off);*bn=rd32(b+off+4);*next=rd32(b+off+8);free(b);return true;
}
/* Forward declarations: dynamic anode growth uses the reserved metadata pool. */
static bool reserved_alloc(struct pfs3_volume *v, uint32_t *block,
                           struct pfs3_error *e);
static bool reserved_set_free(struct pfs3_volume *v, uint32_t block,
                              bool free_bit, struct pfs3_error *e);

/*
 * Allocate a new ABLK and publish it through an already-existing IBLK.
 * This mirrors the common path through original PFS3's big_NewAnodeBlock().
 * Creation of an entirely new IBLK/SBLK is deliberately kept separate: the
 * allocator reports that exact limit instead of pretending the disk is full.
 */
static bool new_anode_block_existing_index(struct pfs3_volume *v,
                                            uint32_t index_block,
                                            uint32_t index_sequence,
                                            uint32_t index_offset,
                                            uint32_t *first_anode,
                                            struct pfs3_error *e)
{
    uint8_t *ib = malloc(v->reserved_block_size);
    uint8_t *ab = calloc(v->reserved_block_size, 1u);
    uint32_t ablock = 0u;
    uint32_t sequence = index_sequence * v->indexes_per_block + index_offset;
    uint32_t candidate;

    if (!ib || !ab) {
        free(ib); free(ab);
        snprintf(e->message, sizeof(e->message),
                 "out of memory creating an anode block");
        return false;
    }
    if (!res_io(v, index_block, ib, false, e) || rd16(ib) != ID_IBLK) goto fail;
    if (12u + (uint64_t)index_offset * 4u + 4u > v->reserved_block_size ||
        rd32(ib + 12u + (size_t)index_offset * 4u) != 0u) {
        snprintf(e->message, sizeof(e->message),
                 "anode index slot changed during allocation");
        goto fail;
    }
    if (!reserved_alloc(v, &ablock, e)) goto fail;

    wr16(ab, ID_ABLK);
    wr32(ab + 4u, v->root.datestamp + 1u);
    wr32(ab + 8u, sequence);
    wr32(ab + 12u, 0u);

    /* Reserve the first entry before making the block reachable. */
    wr32(ab + 16u, 0u);
    wr32(ab + 20u, 0xffffffffu);
    wr32(ab + 24u, 0u);
    if (!res_io(v, ablock, ab, true, e)) goto rollback;

    wr32(ib + 12u + (size_t)index_offset * 4u, ablock);
    wr32(ib + 4u, v->root.datestamp + 1u);
    if (!res_io(v, index_block, ib, true, e)) goto rollback;

    candidate = v->split_anodes ? (sequence << 16)
                                : (sequence * v->anodes_per_block);
    *first_anode = candidate;
    free(ib); free(ab);
    return true;

rollback:
    if (ablock != 0u) {
        struct pfs3_error ignored = {{0}};
        (void)reserved_set_free(v, ablock, true, &ignored);
    }
fail:
    free(ib); free(ab);
    return false;
}

static bool reserve_anode(struct pfs3_volume *v,uint32_t *nr,struct pfs3_error *e){
    uint8_t *ib=malloc(v->reserved_block_size),*ab=malloc(v->reserved_block_size);
    uint32_t grow_ib=0u,grow_is=0u,grow_io=0u;
    bool grow_slot=false;
    if(!ib||!ab){free(ib);free(ab);return false;}
    for(uint32_t is=0;is<100000u;++is){uint32_t ibn;if(!index_block_number(v,is,&ibn,e))break;if(!res_io(v,ibn,ib,false,e)||rd16(ib)!=ID_IBLK)break;
      for(uint32_t io=0;io<v->indexes_per_block;++io){uint32_t abn=rd32(ib+12u+(size_t)io*4u),seq=is*v->indexes_per_block+io;
        if(!abn){if(!grow_slot){grow_slot=true;grow_ib=ibn;grow_is=is;grow_io=io;}continue;}
        if(!res_io(v,abn,ab,false,e)||rd16(ab)!=ID_ABLK)goto bad;
        for(uint32_t ao=0;ao<v->anodes_per_block;++ao){size_t o=16u+(size_t)ao*12u;uint32_t cand=v->split_anodes?((seq<<16)|ao):(seq*v->anodes_per_block+ao);
          if(cand<=PFS3_ANODE_ROOTDIR) continue;
          if(rd32(ab+o)==0&&rd32(ab+o+4)==0&&rd32(ab+o+8)==0){wr32(ab+o,0);wr32(ab+o+4,0xffffffffu);wr32(ab+o+8,0);wr32(ab+4,v->root.datestamp+1u);if(!res_io(v,abn,ab,true,e))goto bad;*nr=cand;free(ib);free(ab);return true;}
        }
      }
    }
    free(ib);free(ab);
    if(grow_slot)return new_anode_block_existing_index(v,grow_ib,grow_is,grow_io,nr,e);
    snprintf(e->message,sizeof(e->message),"anode growth requires creation of a new index block (not yet implemented)");
    return false;
bad:free(ib);free(ab);return false;
}

static bool bitmap_block_location(struct pfs3_volume *v,uint32_t bmseq,uint32_t *block,struct pfs3_error *e){
    uint32_t per=v->indexes_per_block,indexseq=bmseq/per,indexoff=bmseq%per;uint8_t *root=malloc(v->reserved_block_size),*mi=malloc(v->reserved_block_size);if(!root||!mi){free(root);free(mi);return false;}
    if(!root_io(v,root,false,e)){free(root);free(mi);return false;}uint32_t mib=rd32(root+96u+(size_t)indexseq*4u);free(root);
    if(!mib||!res_io(v,mib,mi,false,e)||rd16(mi)!=ID_BMIBLK||12u+(uint64_t)indexoff*4u+4u>v->reserved_block_size){free(mi);snprintf(e->message,sizeof(e->message),"invalid bitmap index");return false;}
    *block=rd32(mi+12u+(size_t)indexoff*4u);free(mi);return *block!=0;
}
static bool bitmap_set(struct pfs3_volume *v,uint32_t block,bool freebit,struct pfs3_error *e){
    uint32_t start=v->root.last_reserved+1u;if(block<start||block>=v->root.disksize_blocks){snprintf(e->message,sizeof(e->message),"data block out of range");return false;}
    uint32_t rel=block-start,longnr=rel/32u,bit=rel%32u,longs=(v->reserved_block_size-12u)/4u,bmseq=longnr/longs,off=longnr%longs,bmb;uint8_t *b=malloc(v->reserved_block_size);if(!b)return false;
    if(!bitmap_block_location(v,bmseq,&bmb,e)||!res_io(v,bmb,b,false,e)||rd16(b)!=ID_BMBLK){free(b);return false;}uint32_t val=rd32(b+12u+(size_t)off*4u),mask=0x80000000u>>bit;val=freebit?(val|mask):(val&~mask);wr32(b+12u+(size_t)off*4u,val);wr32(b+4,v->root.datestamp+1u);bool ok=res_io(v,bmb,b,true,e);free(b);return ok;
}
static bool bitmap_is_free(struct pfs3_volume *v,uint32_t block,bool *isfree,struct pfs3_error *e){
    uint32_t start=v->root.last_reserved+1u,rel=block-start,longnr=rel/32u,bit=rel%32u,longs=(v->reserved_block_size-12u)/4u,bmseq=longnr/longs,off=longnr%longs,bmb;uint8_t *b=malloc(v->reserved_block_size);if(!b)return false;
    if(!bitmap_block_location(v,bmseq,&bmb,e)||!res_io(v,bmb,b,false,e)||rd16(b)!=ID_BMBLK){free(b);return false;}*isfree=(rd32(b+12u+(size_t)off*4u)&(0x80000000u>>bit))!=0;free(b);return true;
}
static bool alloc_run(struct pfs3_volume *v,uint32_t count,uint32_t *start,struct pfs3_error *e){
    uint32_t first=v->root.last_reserved+1u,last=v->root.disksize_blocks;for(uint32_t b=first;b+count<=last;++b){bool ok=true;
      for(uint32_t j=0;j<count;++j){bool f;if(!bitmap_is_free(v,b+j,&f,e))return false;if(!f){ok=false;b+=j;break;}}
      if(ok){for(uint32_t j=0;j<count;++j)if(!bitmap_set(v,b+j,false,e))return false;*start=b;return true;}}
    snprintf(e->message,sizeof(e->message),"no contiguous run of %" PRIu32 " free blocks",count);return false;
}


static bool update_root_counts(struct pfs3_volume *v, int64_t delta, struct pfs3_error *e);

struct real_extent {
    uint32_t anode;
    uint32_t start;
    uint32_t count;
};

struct real_chain {
    struct real_extent *items;
    size_t count;
    size_t capacity;
    uint32_t total_blocks;
};

static void chain_reset(struct real_chain *chain)
{
    free(chain->items);
    memset(chain, 0, sizeof(*chain));
}

static bool chain_push(struct real_chain *chain, uint32_t anode,
                       uint32_t start, uint32_t count,
                       struct pfs3_error *e)
{
    if (chain->count == chain->capacity) {
        size_t next_capacity = chain->capacity ? chain->capacity * 2u : 8u;
        struct real_extent *next;
        if (next_capacity < chain->capacity ||
            next_capacity > SIZE_MAX / sizeof(*chain->items)) {
            snprintf(e->message, sizeof(e->message), "extent chain is too large");
            return false;
        }
        next = realloc(chain->items, next_capacity * sizeof(*chain->items));
        if (!next) {
            snprintf(e->message, sizeof(e->message), "out of memory building extent chain");
            return false;
        }
        chain->items = next;
        chain->capacity = next_capacity;
    }
    chain->items[chain->count].anode = anode;
    chain->items[chain->count].start = start;
    chain->items[chain->count].count = count;
    chain->count++;
    chain->total_blocks += count;
    return true;
}

static bool load_chain(struct pfs3_volume *v, uint32_t head,
                       struct real_chain *chain, struct pfs3_error *e)
{
    uint32_t current = head;
    uint32_t steps = 0u;
    chain_reset(chain);
    while (current != 0u) {
        uint32_t count, start, next;
        if (++steps > MAX_CHAIN ||
            !get_anode(v, current, &count, &start, &next, e)) {
            chain_reset(chain);
            return false;
        }
        if ((count == 0u && start != 0xffffffffu && start != 0u) ||
            (count != 0u && (start == 0xffffffffu || start == 0u))) {
            snprintf(e->message, sizeof(e->message),
                     "invalid anode geometry in chain at %" PRIu32, current);
            chain_reset(chain);
            return false;
        }
        if (!chain_push(chain, current, start, count, e)) {
            chain_reset(chain);
            return false;
        }
        current = next;
    }
    if (chain->count == 0u) {
        snprintf(e->message, sizeof(e->message), "empty anode chain");
        return false;
    }
    return true;
}

static bool release_chain_allocation(struct pfs3_volume *v,
                                     struct real_chain *chain,
                                     bool clear_head,
                                     bool update_count,
                                     struct pfs3_error *e)
{
    uint64_t total = 0u;
    size_t i;
    for (i = 0u; i < chain->count; ++i) {
        uint32_t j;
        for (j = 0u; j < chain->items[i].count; ++j) {
            if (!bitmap_set(v, chain->items[i].start + j, true, e)) return false;
        }
        total += chain->items[i].count;
    }
    for (i = chain->count; i-- > 0u;) {
        if (i == 0u && !clear_head) continue;
        if (!set_anode(v, chain->items[i].anode, 0u, 0u, 0u, e)) return false;
    }
    if (update_count && total != 0u) {
        if (total > INT64_MAX || !update_root_counts(v, (int64_t)total, e)) return false;
    }
    return true;
}

static bool allocate_fragmented_chain(struct pfs3_volume *v,
                                      uint32_t head_anode,
                                      uint32_t blocks,
                                      struct real_chain *chain,
                                      struct pfs3_error *e)
{
    uint32_t first = v->root.last_reserved + 1u;
    uint32_t last = v->root.disksize_blocks;
    uint32_t remaining = blocks;
    uint32_t b = first;
    bool first_extent = true;

    chain_reset(chain);
    if (blocks == 0u) {
        return chain_push(chain, head_anode, 0xffffffffu, 0u, e);
    }

    while (b < last && remaining != 0u) {
        bool is_free;
        uint32_t run_start, run_count = 0u;
        uint32_t anode = head_anode;
        uint32_t j;

        if (!bitmap_is_free(v, b, &is_free, e)) goto fail;
        if (!is_free) { ++b; continue; }
        run_start = b;
        while (b < last && remaining != 0u) {
            if (!bitmap_is_free(v, b, &is_free, e)) goto fail;
            if (!is_free) break;
            ++run_count;
            ++b;
            --remaining;
        }
        if (!first_extent) {
            if (!reserve_anode(v, &anode, e)) goto fail;
        }
        if (!chain_push(chain, anode, run_start, run_count, e)) {
            if (!first_extent) (void)set_anode(v, anode, 0u, 0u, 0u, e);
            goto fail;
        }
        for (j = 0u; j < run_count; ++j) {
            if (!bitmap_set(v, run_start + j, false, e)) goto fail;
        }
        first_extent = false;
        if (b < last && remaining != 0u) ++b;
    }

    if (remaining != 0u) {
        snprintf(e->message, sizeof(e->message),
                 "not enough free blocks for fragmented allocation (%" PRIu32 " short)",
                 remaining);
        goto fail;
    }
    return true;

fail:
    if (chain->count != 0u) {
        struct pfs3_error ignored = {{0}};
        (void)release_chain_allocation(v, chain, false, false, &ignored);
    }
    chain_reset(chain);
    return false;
}

static bool commit_chain(struct pfs3_volume *v, const struct real_chain *chain,
                         struct pfs3_error *e)
{
    size_t i;
    if (chain->count == 0u) {
        snprintf(e->message, sizeof(e->message), "cannot commit empty extent chain");
        return false;
    }
    /* Publish tail-to-head so the head is the final pointer made visible. */
    for (i = chain->count; i-- > 0u;) {
        uint32_t next = (i + 1u < chain->count) ? chain->items[i + 1u].anode : 0u;
        uint32_t start = chain->items[i].count ? chain->items[i].start : 0xffffffffu;
        if (!set_anode(v, chain->items[i].anode,
                       chain->items[i].count, start, next, e)) return false;
    }
    return true;
}

static bool write_pattern_chain(struct pfs3_volume *v,
                                const struct real_chain *chain,
                                uint64_t size, uint32_t seed,
                                struct pfs3_error *e)
{
    uint8_t *block = calloc(v->fs_block_size, 1u);
    uint32_t x = seed ? seed : 1u;
    uint64_t done = 0u;
    size_t i;
    if (!block) {
        snprintf(e->message, sizeof(e->message), "out of memory writing fragmented file");
        return false;
    }
    for (i = 0u; i < chain->count && done < size; ++i) {
        uint32_t j;
        for (j = 0u; j < chain->items[i].count && done < size; ++j) {
            size_t take = (size - done < v->fs_block_size)
                        ? (size_t)(size - done) : v->fs_block_size;
            size_t k;
            memset(block, 0, v->fs_block_size);
            for (k = 0u; k < take; ++k) {
                x = x * 1664525u + 1013904223u;
                block[k] = (uint8_t)(x >> 24);
            }
            if (!fs_io(v, chain->items[i].start + j, block, true, e)) {
                free(block);
                return false;
            }
            done += take;
        }
    }
    free(block);
    if (done != size) {
        snprintf(e->message, sizeof(e->message), "fragmented write length mismatch");
        return false;
    }
    return true;
}

static bool root_cluster_io(struct pfs3_volume *v, uint8_t *buffer,
                            bool write, struct pfs3_error *e)
{
    uint64_t bytes64 = (uint64_t)v->root.root_cluster_blocks * v->fs_block_size;
    if (bytes64 == 0u || bytes64 > SIZE_MAX) {
        snprintf(e->message, sizeof(e->message), "invalid root cluster size");
        return false;
    }
    return io_abs(v->image,
                  v->partition.offset_bytes + (uint64_t)ROOT_BLOCK * v->fs_block_size,
                  buffer, (size_t)bytes64, write, e);
}

static bool reserved_set_free(struct pfs3_volume *v, uint32_t block,
                              bool free_bit, struct pfs3_error *e)
{
    uint32_t cluster = v->reserved_block_size / v->fs_block_size;
    uint32_t index;
    uint32_t total;
    uint32_t word, bit, value, mask;
    size_t root_bytes;
    size_t bitmap_offset;
    uint8_t *root;

    if (cluster == 0u || block < v->root.first_reserved ||
        block > v->root.last_reserved ||
        (block - v->root.first_reserved) % cluster != 0u) {
        snprintf(e->message, sizeof(e->message), "reserved block is out of range");
        return false;
    }
    total = (v->root.last_reserved - v->root.first_reserved) / cluster + 1u;
    index = (block - v->root.first_reserved) / cluster;
    if (index >= total) return false;
    root_bytes = (size_t)v->root.root_cluster_blocks * v->fs_block_size;
    root = malloc(root_bytes);
    if (!root) return false;
    if (!root_cluster_io(v, root, false, e)) { free(root); return false; }
    bitmap_offset = 512u + 12u;
    word = index / 32u;
    bit = index % 32u;
    if (512u + 12u > root_bytes ||
        bitmap_offset + (size_t)word * 4u + 4u > root_bytes ||
        rd16(root + 512u) != ID_BMBLK) {
        free(root);
        snprintf(e->message, sizeof(e->message), "invalid reserved bitmap in root cluster");
        return false;
    }
    value = rd32(root + bitmap_offset + (size_t)word * 4u);
    mask = 0x80000000u >> bit;
    if (free_bit) value |= mask; else value &= ~mask;
    wr32(root + bitmap_offset + (size_t)word * 4u, value);
    if (free_bit) {
        if (v->root.reserved_free == UINT32_MAX) { free(root); return false; }
        v->root.reserved_free++;
    } else {
        if (v->root.reserved_free == 0u) { free(root); return false; }
        v->root.reserved_free--;
    }
    v->root.datestamp++;
    wr32(root + 8u, v->root.datestamp);
    wr32(root + 60u, v->root.reserved_free);
    if (!root_cluster_io(v, root, true, e)) { free(root); return false; }
    free(root);
    return true;
}

static bool reserved_alloc(struct pfs3_volume *v, uint32_t *block,
                           struct pfs3_error *e)
{
    uint32_t cluster = v->reserved_block_size / v->fs_block_size;
    uint32_t total;
    size_t root_bytes;
    uint8_t *root;
    uint32_t i;

    if (cluster == 0u || v->root.reserved_free == 0u) {
        snprintf(e->message, sizeof(e->message), "no free reserved blocks");
        return false;
    }
    total = (v->root.last_reserved - v->root.first_reserved) / cluster + 1u;
    root_bytes = (size_t)v->root.root_cluster_blocks * v->fs_block_size;
    root = malloc(root_bytes);
    if (!root) return false;
    if (!root_cluster_io(v, root, false, e)) { free(root); return false; }
    if (root_bytes < 524u || rd16(root + 512u) != ID_BMBLK) {
        free(root);
        snprintf(e->message, sizeof(e->message), "invalid reserved bitmap in root cluster");
        return false;
    }
    for (i = 0u; i < total; ++i) {
        size_t off = 512u + 12u + (size_t)(i / 32u) * 4u;
        uint32_t value;
        if (off + 4u > root_bytes) break;
        value = rd32(root + off);
        if ((value & (0x80000000u >> (i % 32u))) != 0u) {
            *block = v->root.first_reserved + i * cluster;
            free(root);
            return reserved_set_free(v, *block, false, e);
        }
    }
    free(root);
    snprintf(e->message, sizeof(e->message), "reserved bitmap has no allocatable block");
    return false;
}

static bool append_new_root_dirblock(struct pfs3_volume *v,
                                     const uint8_t *entry, size_t entry_size,
                                     uint32_t tail_anode,
                                     struct pfs3_error *e)
{
    uint32_t new_anode = 0u;
    uint32_t new_block = 0u;
    uint32_t tail_count, tail_start, tail_next;
    uint8_t *block = NULL;
    bool linked = false;

    if (!reserve_anode(v, &new_anode, e)) return false;
    if (!reserved_alloc(v, &new_block, e)) {
        (void)set_anode(v, new_anode, 0u, 0u, 0u, e);
        return false;
    }
    block = calloc(v->reserved_block_size, 1u);
    if (!block) goto fail;
    wr16(block, ID_DBLK);
    wr32(block + 4u, v->root.datestamp + 1u);
    wr32(block + 12u, PFS3_ANODE_ROOTDIR);
    wr32(block + 16u, 0u);
    memcpy(block + 20u, entry, entry_size);
    block[20u + entry_size] = 0u;
    if (!res_io(v, new_block, block, true, e)) goto fail;
    if (!set_anode(v, new_anode, 1u, new_block, 0u, e)) goto fail;
    if (!get_anode(v, tail_anode, &tail_count, &tail_start, &tail_next, e) ||
        tail_next != 0u) {
        snprintf(e->message, sizeof(e->message), "root directory tail changed during extension");
        goto fail;
    }
    if (!set_anode(v, tail_anode, tail_count, tail_start, new_anode, e)) goto fail;
    linked = true;
    free(block);
    return true;

fail:
    free(block);
    if (!linked) {
        struct pfs3_error ignored = {{0}};
        if (new_anode != 0u) (void)set_anode(v, new_anode, 0u, 0u, 0u, &ignored);
        if (new_block != 0u) (void)reserved_set_free(v, new_block, true, &ignored);
    }
    return false;
}
static bool update_root_counts(struct pfs3_volume *v,int64_t delta,struct pfs3_error *e){
    uint8_t *r=malloc(v->reserved_block_size);if(!r)return false;if(!root_io(v,r,false,e)){free(r);return false;}uint32_t bf=rd32(r+68),ds=rd32(r+8);if(delta<0&&(uint64_t)(-delta)>bf){free(r);return false;}bf=(uint32_t)((int64_t)bf+delta);wr32(r+68,bf);wr32(r+8,ds+1u);bool ok=root_io(v,r,true,e);free(r);v->root.blocks_free=bf;v->root.datestamp=ds+1u;return ok;
}
static void amiga_now(uint16_t *d,uint16_t *m,uint16_t *t){time_t now=time(NULL),ep=(time_t)252460800,x=now>ep?now-ep:0;*d=(uint16_t)((uint64_t)x/86400u);x%=86400;*m=(uint16_t)(x/60);*t=(uint16_t)((x%60)*50);}


static bool prune_empty_root_dirblock(struct pfs3_volume *v, uint32_t block_number,
                                      struct pfs3_error *e)
{
    uint8_t *block = malloc(v->reserved_block_size);
    uint32_t current = PFS3_ANODE_ROOTDIR;
    uint32_t previous = 0u;
    uint32_t steps = 0u;

    if (!block) return false;
    if (!res_io(v, block_number, block, false, e) || rd16(block) != ID_DBLK) {
        free(block);
        return false;
    }
    if (block[20u] != 0u) {
        free(block);
        return true;
    }
    free(block);

    while (current != 0u) {
        uint32_t count, start, next;
        if (++steps > MAX_CHAIN ||
            !get_anode(v, current, &count, &start, &next, e)) return false;
        if (start == block_number) {
            uint32_t prev_count, prev_start, prev_next;
            if (current == PFS3_ANODE_ROOTDIR || count != 1u || previous == 0u) {
                return true;
            }
            if (!get_anode(v, previous, &prev_count, &prev_start, &prev_next, e) ||
                prev_next != current) {
                snprintf(e->message, sizeof(e->message),
                         "root directory predecessor changed during prune");
                return false;
            }
            if (!set_anode(v, previous, prev_count, prev_start, next, e) ||
                !set_anode(v, current, 0u, 0u, 0u, e) ||
                !reserved_set_free(v, block_number, true, e)) return false;
            return true;
        }
        previous = current;
        current = next;
    }
    snprintf(e->message, sizeof(e->message),
             "empty root directory block is not in the root chain");
    return false;
}

static bool append_root_entry_at(struct pfs3_volume *v,const char *name,uint32_t anode,uint64_t size,uint8_t prot,const char *comment,uint16_t day,uint16_t minute,uint16_t tick,struct pfs3_error *e){
    size_t nl=strlen(name),cl=strlen(comment),base=20u+nl+1u+cl,esize=(base+1u)&~1u;
    uint8_t record[256];
    uint32_t cur=PFS3_ANODE_ROOTDIR,steps=0,tail=PFS3_ANODE_ROOTDIR;
    uint8_t *b=malloc(v->reserved_block_size);
    if(v->dir_extension)esize+=2u;
    if(esize>255u||!b){snprintf(e->message,sizeof(e->message),"entry too long or out of memory");free(b);return false;}
    memset(record,0,sizeof(record));
    record[0]=(uint8_t)esize;record[1]=(uint8_t)(int8_t)ST_FILE;wr32(record+2,anode);wr32(record+6,(uint32_t)size);
    wr16(record+10,day);wr16(record+12,minute);wr16(record+14,tick);
    record[16]=prot;record[17]=(uint8_t)nl;memcpy(record+18,name,nl);record[18+nl]=(uint8_t)cl;memcpy(record+19+nl,comment,cl);
    if(v->dir_extension)wr16(record+esize-2u,0u);
    while(cur){uint32_t nblocks,bn,next;if(++steps>MAX_CHAIN||!get_anode(v,cur,&nblocks,&bn,&next,e))goto bad;tail=cur;
      for(uint32_t i=0;i<nblocks;++i){size_t p=20u;if(!res_io(v,bn+i,b,false,e)||rd16(b)!=ID_DBLK)goto bad;
        while(p<v->reserved_block_size&&b[p]){uint8_t n=b[p];if(n<20u||p+n>v->reserved_block_size)goto bad;p+=n;}
        if(p+esize+1u<v->reserved_block_size){memcpy(b+p,record,esize);b[p+esize]=0u;wr32(b+4,v->root.datestamp+1u);{bool ok=res_io(v,bn+i,b,true,e);free(b);return ok;}}}
      cur=next;}
    free(b);
    return append_new_root_dirblock(v,record,esize,tail,e);
bad:free(b);if(!e->message[0])snprintf(e->message,sizeof(e->message),"invalid root directory chain");return false;
}
static bool append_root_entry(struct pfs3_volume *v,const char *name,uint32_t anode,uint64_t size,uint8_t prot,const char *comment,struct pfs3_error *e){
    uint16_t day,minute,tick;
    amiga_now(&day,&minute,&tick);
    return append_root_entry_at(v,name,anode,size,prot,comment,day,minute,tick,e);
}
static void fill_pattern(uint8_t *p,size_t n,uint32_t seed){uint32_t x=seed?seed:1u;for(size_t i=0;i<n;++i){x=x*1664525u+1013904223u;p[i]=(uint8_t)(x>>24);}}
static uint64_t hash64(const uint8_t *p,size_t n){uint64_t h=1469598103934665603ull;for(size_t i=0;i<n;++i){h^=p[i];h*=1099511628211ull;}return h;}
static bool write_created_file(struct pfs3_volume *v,const char *name,size_t size,uint32_t seed,uint8_t prot,const char *comment,uint64_t *hout,struct pfs3_error *e){
    uint32_t anode=0u;
    uint32_t blocks=(uint32_t)((size+v->fs_block_size-1u)/v->fs_block_size);
    struct real_chain chain={0};
    uint8_t *hash_data=NULL;
    bool committed=false;
    if(!reserve_anode(v,&anode,e))return false;
    if(!allocate_fragmented_chain(v,anode,blocks,&chain,e)){
        (void)set_anode(v,anode,0u,0u,0u,e);
        return false;
    }
    if(!write_pattern_chain(v,&chain,size,seed,e))goto fail;
    if(!commit_chain(v,&chain,e))goto fail;
    committed=true;
    if(blocks&&!update_root_counts(v,-(int64_t)blocks,e))goto fail;
    if(!append_root_entry(v,name,anode,size,prot,comment,e))goto fail;
    hash_data=malloc(size?size:1u);
    if(!hash_data){snprintf(e->message,sizeof(e->message),"out of memory hashing generated file");goto fail;}
    fill_pattern(hash_data,size,seed);*hout=hash64(hash_data,size);free(hash_data);chain_reset(&chain);return true;
fail:
    {struct pfs3_error ignored={{0}};
     if(committed){(void)release_chain_allocation(v,&chain,true,blocks!=0u,&ignored);}else{(void)release_chain_allocation(v,&chain,false,false,&ignored);(void)set_anode(v,anode,0u,0u,0u,&ignored);}}
    chain_reset(&chain);free(hash_data);return false;
}
struct verify_ctx{struct pfs3_volume *v;struct pfs3_error *e;bool failed;uint64_t files,dirs,bytes;};
static int verify_cb(const struct pfs3_dir_entry *de,void *ud){struct verify_ctx *c=ud;if(pfs3_type_is_directory(de->type)){c->dirs++;if(!pfs3_list_directory(c->v,de->anode,verify_cb,c,c->e)){c->failed=true;return -1;}}else if(pfs3_type_is_file(de->type)){c->files++;c->bytes+=de->size;if(!pfs3_validate_file(c->v,de,c->e)){c->failed=true;return -1;}}return 0;}
static bool traversal_verify(struct pfs3_volume *v,struct pfs3_error *e,struct verify_ctx *out){struct verify_ctx c={.v=v,.e=e};bool ok=pfs3_list_directory(v,PFS3_ANODE_ROOTDIR,verify_cb,&c,e)&&!c.failed;if(out)*out=c;return ok;}
static bool verify_content(struct pfs3_volume *v,const char *name,size_t size,uint32_t seed,uint64_t expect,struct pfs3_error *e){
    struct pfs3_dir_entry de;bool root;if(!pfs3_lookup_path(v,name,&de,&root,e)||root||de.size!=size)return false;uint8_t *want=malloc(size?size:1),*blk=malloc(v->fs_block_size);if(!want||!blk){free(want);free(blk);return false;}fill_pattern(want,size,seed);uint64_t h=1469598103934665603ull;uint32_t an=de.anode,steps=0;size_t done=0;
    while(an&&done<size){uint32_t cl,bn,next;if(++steps>MAX_CHAIN||!get_anode(v,an,&cl,&bn,&next,e)){free(want);free(blk);return false;}for(uint32_t i=0;i<cl&&done<size;++i){if(!fs_io(v,bn+i,blk,false,e)){free(want);free(blk);return false;}size_t take=size-done<v->fs_block_size?size-done:v->fs_block_size;if(memcmp(blk,want+done,take)!=0){snprintf(e->message,sizeof(e->message),"content mismatch in %s",name);free(want);free(blk);return false;}for(size_t j=0;j<take;++j){h^=blk[j];h*=1099511628211ull;}done+=take;}an=next;}
    free(want);free(blk);if(done!=size||h!=expect){snprintf(e->message,sizeof(e->message),"hash/length mismatch in %s",name);return false;}return true;
}
static bool sync_image(struct pfs3_image *im){return fflush(im->fp)==0&&fsync(fileno(im->fp))==0;}
static void usage(void){puts("pfs3compat - experimental real-volume write compatibility suite\n\nUsage:\n  pfs3compat IMAGE.hdf [--partition N|--partition-name NAME|--raw]\n\nIMPORTANT: IMAGE is modified in place. Use only a disposable HDF copy.\nThe suite creates six root files (0 B through 64 KiB), writes real data blocks,\nsets comments/protection bits, reopens the image, verifies every byte, then runs\na full read-only traversal verification. Existing files are never modified.");}
/* This legacy writer encodes classic directory records only.  Keep its
 * supported classic workflow, but refuse profiles whose packed fsizex field
 * it cannot preserve before it performs any write. */
static bool legacy_write_profile_supported(const struct pfs3_volume *v,
                                           struct pfs3_error *e){
    if(v->root.options & PFS3_MODE_INDEXING){snprintf(e->message,sizeof(e->message),"legacy raw writer refuses indexed directory volumes");return false;}
    if(v->large_file){snprintf(e->message,sizeof(e->message),"legacy raw writer refuses PFS2 large-file volumes (directory extensions unsupported)");return false;}
    return pfs3_volume_write_supported(v,e);
}
int main(int argc,char **argv){
    if(argc<2){usage();return 2;}const char *path=argv[1];struct pfs3_open_options opt={0};for(int i=2;i<argc;++i){if(!strcmp(argv[i],"--raw"))opt.raw=true;else if(!strcmp(argv[i],"--partition")&&i+1<argc){opt.partition_set=true;opt.partition_index=(unsigned)strtoul(argv[++i],NULL,0);}else if(!strcmp(argv[i],"--partition-name")&&i+1<argc){opt.partition_name_set=true;snprintf(opt.partition_name,sizeof(opt.partition_name),"%s",argv[++i]);}else{fprintf(stderr,"bad option: %s\n",argv[i]);return 2;}}
    struct stat st;if(lstat(path,&st)!=0||!S_ISREG(st.st_mode)||S_ISLNK(st.st_mode)){fprintf(stderr,"error: IMAGE must be a regular non-symlink file\n");return 1;}
    struct pfs3_image im;struct pfs3_volume v;struct pfs3_error e={{0}};if(!pfs3_image_open_rw(&im,path,&e)||!pfs3_volume_open(&v,&im,&opt,&e)){fprintf(stderr,"open failed: %s\n",e.message);return 1;}if(!legacy_write_profile_supported(&v,&e)){fprintf(stderr,"write refused: %s\n",e.message);pfs3_image_close(&im);return 1;}
    struct verify_ctx before;if(!traversal_verify(&v,&e,&before)){fprintf(stderr,"pre-write verify failed: %s\n",e.message);pfs3_image_close(&im);return 1;}printf("PASS: pre-write traversal (%" PRIu64 " files, %" PRIu64 " directories)\n",before.files,before.dirs);
    struct {const char *name;size_t size;uint32_t seed;uint8_t prot;const char *comment;uint64_t hash;} t[]={
      {"LP3.ZERO",0,1,0,"libpfs3 zero-byte compatibility file",0},{"LP3.ONE",1,2,0,"libpfs3 one-byte compatibility file",0},{"LP3.127",127,3,0,"libpfs3 127-byte compatibility file",0},{"LP3.512",512,4,0,"libpfs3 one-block compatibility file",0},{"LP3.4K",4096,5,0,"libpfs3 multi-block compatibility file",0},{"LP3.64K",65536,6,0,"libpfs3 64 KiB compatibility file",0}};
    for(size_t i=0;i<sizeof(t)/sizeof(t[0]);++i){struct pfs3_dir_entry de;bool root;if(pfs3_lookup_path(&v,t[i].name,&de,&root,&e)){fprintf(stderr,"refusing: %s already exists\n",t[i].name);pfs3_image_close(&im);return 1;}}
    for(size_t i=0;i<sizeof(t)/sizeof(t[0]);++i){if(!write_created_file(&v,t[i].name,t[i].size,t[i].seed,t[i].prot,t[i].comment,&t[i].hash,&e)){fprintf(stderr,"write failed for %s: %s\n",t[i].name,e.message);pfs3_image_close(&im);return 1;}printf("PASS: created %-8s %6zu bytes hash=%016" PRIx64 "\n",t[i].name,t[i].size,t[i].hash);}
    if(!sync_image(&im)){fprintf(stderr,"sync failed: %s\n",strerror(errno));pfs3_image_close(&im);return 1;}pfs3_image_close(&im);
    if(!pfs3_image_open(&im,path,&e)||!pfs3_volume_open(&v,&im,&opt,&e)){fprintf(stderr,"reopen failed: %s\n",e.message);return 1;}
    for(size_t i=0;i<sizeof(t)/sizeof(t[0]);++i){if(!verify_content(&v,t[i].name,t[i].size,t[i].seed,t[i].hash,&e)){fprintf(stderr,"content verify failed for %s: %s\n",t[i].name,e.message);pfs3_image_close(&im);return 1;}}
    struct verify_ctx after;if(!traversal_verify(&v,&e,&after)){fprintf(stderr,"post-write traversal failed: %s\n",e.message);pfs3_image_close(&im);return 1;}pfs3_image_close(&im);
    printf("PASS: all generated contents verified byte-for-byte\nPASS: post-write full traversal (%" PRIu64 " files, %" PRIu64 " directories, %" PRIu64 " bytes)\n",after.files,after.dirs,after.bytes);
    printf("\nMount this disposable copy in Amiberry and test LP3.* in the root.\nExpected: six files, comments visible, RWED protection, and LP3.64K opens/copies/deletes normally.\n");return 0;
}
