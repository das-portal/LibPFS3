#ifndef PFS3_INTERNAL_H
#define PFS3_INTERNAL_H
#include "pfs3.h"
char *pfs3_object_start(const struct pfs3_volume *, char *, struct pfs3_error *);
#define PFS3_DIR_SIZE_HIGH_FLAG (1u << 10)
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
