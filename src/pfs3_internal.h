#ifndef PFS3_INTERNAL_H
#define PFS3_INTERNAL_H
#include "pfs3.h"
char *pfs3_object_start(const struct pfs3_volume *, char *, struct pfs3_error *);
#define PFS3_DIR_SIZE_HIGH_FLAG (1u << 10)
#define PFS3_DIR_HEADER_SIZE 20u
#define PFS3_IX_NODE_HEADER_SIZE 4u
#define PFS3_IX_ITEM_SIZE 8u
#define PFS3_IX_TAG_LEAF  0xfffdu
#define PFS3_IX_TAG_ROOT  0xfffeu
#define PFS3_IX_TAG_INDEX 0xffffu
static inline bool pfs3_directory_indexing(const struct pfs3_volume *v)
{
    return (v->root.options & PFS3_MODE_INDEXING) != 0u;
}
bool pfs3_indexed_dir_block(const struct pfs3_volume *, uint32_t, uint32_t,
                            bool, const uint8_t *, uint16_t *, struct pfs3_error *);
int pfs3_index_name_compare(const char *, const char *);
uint32_t pfs3_index_name_hash(const uint8_t *, size_t);
bool pfs3_dir_size_high(const uint8_t *, size_t, size_t *, uint16_t *);
/* Private I/O/transaction interface. No application may bypass this layer. */
bool pfs3_storage_open(struct pfs3_image *, const char *, bool, struct pfs3_error *);
void pfs3_storage_close(struct pfs3_image *);
bool pfs3_storage_read(struct pfs3_image *, uint64_t, void *, size_t, struct pfs3_error *);
bool pfs3_storage_write(struct pfs3_image *, uint64_t, const void *, size_t, struct pfs3_error *);
bool pfs3_storage_sync(struct pfs3_image *, struct pfs3_error *);
bool pfs3_transaction_begin(struct pfs3_volume *, struct pfs3_error *);
bool pfs3_transaction_end(struct pfs3_volume *, bool, struct pfs3_error *);
#endif
