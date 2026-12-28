/* Minimal test shim: callback API only. No kernel mount or libfuse runtime. */
#ifndef AUDIT_FUSE_SHIM_H
#define AUDIT_FUSE_SHIM_H
#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
struct fuse_file_info { int flags; uint64_t fh; unsigned direct_io; unsigned keep_cache; };
#define FUSE_CAP_WRITEBACK_CACHE (1u << 16)
struct fuse_conn_info { unsigned int want; };
struct fuse_config { int direct_io, kernel_cache, nullpath_ok, hard_remove; double entry_timeout, attr_timeout, negative_timeout; };
struct fuse_context { void *private_data; };
enum fuse_fill_dir_flags { FUSE_FILL_DIR_PLUS = 2 };
enum fuse_readdir_flags { FUSE_READDIR_PLUS = 1 };
typedef int (*fuse_fill_dir_t)(void *, const char *, const struct stat *, off_t, enum fuse_fill_dir_flags);
struct fuse_operations {
 int (*getattr)(const char *,struct stat *,struct fuse_file_info *);
 int (*opendir)(const char *,struct fuse_file_info *);
 int (*releasedir)(const char *,struct fuse_file_info *);
 int (*readdir)(const char *,void *,fuse_fill_dir_t,off_t,struct fuse_file_info *,enum fuse_readdir_flags);
 int (*open)(const char *,struct fuse_file_info *);
 int (*create)(const char *,mode_t,struct fuse_file_info *);
 int (*read)(const char *,char *,size_t,off_t,struct fuse_file_info *);
 int (*write)(const char *,const char *,size_t,off_t,struct fuse_file_info *);
 int (*flush)(const char *,struct fuse_file_info *);
 int (*fsync)(const char *,int,struct fuse_file_info *);
 int (*release)(const char *,struct fuse_file_info *);
 int (*truncate)(const char *,off_t,struct fuse_file_info *);
 int (*mkdir)(const char *,mode_t);
 int (*unlink)(const char *);
 int (*rmdir)(const char *);
 int (*rename)(const char *,const char *,unsigned int);
 int (*chmod)(const char *,mode_t,struct fuse_file_info *);
 int (*access)(const char *,int);
 int (*statfs)(const char *,struct statvfs *);
 int (*getxattr)(const char *,const char *,char *,size_t);
 int (*listxattr)(const char *,char *,size_t);
 int (*setxattr)(const char *,const char *,const char *,size_t,int);
 void *(*init)(struct fuse_conn_info *,struct fuse_config *);
 void (*destroy)(void *);
};
struct fuse_context *fuse_get_context(void);
int fuse_main(int,char **,const struct fuse_operations *,void *);
#endif
