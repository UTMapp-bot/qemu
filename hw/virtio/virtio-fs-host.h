/*
 * Host side of the built-in virtio-fs device: a directory tree of the host
 *
 * The tree is addressed as FUSE does it, by node IDs that lookups hand out.
 * Everything here may be called from several threads at once.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_VIRTIO_VIRTIO_FS_HOST_H
#define HW_VIRTIO_VIRTIO_FS_HOST_H

#include "qemu/iov.h"

/* Node ID of the shared directory itself, given by the FUSE protocol */
#define VIRTIO_FS_ROOT_ID 1

typedef struct VirtIOFSHost VirtIOFSHost;
typedef struct VirtIOFSHandle VirtIOFSHandle;

typedef struct VirtIOFSHostConfig {
    const char *path;
    bool readonly;
    /* What the guest sees as the owner of files the QEMU process owns */
    bool has_uid;
    bool has_gid;
    uint32_t uid;
    uint32_t gid;
} VirtIOFSHostConfig;

/* File attributes as the guest sees them */
typedef struct VirtIOFSAttr {
    uint64_t ino;
    uint64_t size;
    uint64_t blocks;
    struct timespec atime;
    struct timespec mtime;
    struct timespec ctime;
    uint32_t mode;
    uint32_t nlink;
    uint32_t uid;
    uint32_t gid;
    uint32_t rdev;              /* in Linux' encoding */
    uint32_t blksize;
} VirtIOFSAttr;

typedef struct VirtIOFSEntry {
    uint64_t nodeid;
    bool submount;              /* directory on another file system */
    VirtIOFSAttr attr;
} VirtIOFSEntry;

/* Who creates a file, and with what mode */
typedef struct VirtIOFSCreds {
    uint32_t uid;
    uint32_t gid;
    uint32_t mode;
} VirtIOFSCreds;

enum {
    VIRTIO_FS_SET_MODE      = 1 << 0,
    VIRTIO_FS_SET_UID       = 1 << 1,
    VIRTIO_FS_SET_GID       = 1 << 2,
    VIRTIO_FS_SET_SIZE      = 1 << 3,
    VIRTIO_FS_SET_ATIME     = 1 << 4,
    VIRTIO_FS_SET_MTIME     = 1 << 5,
    /* the size change takes away the set-user-ID and set-group-ID bits */
    VIRTIO_FS_KILL_SUIDGID  = 1 << 6,
};

typedef struct VirtIOFSSetattr {
    unsigned valid;             /* VIRTIO_FS_SET_* */
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    uint64_t size;
    struct timespec atime;      /* UTIME_NOW is allowed */
    struct timespec mtime;
} VirtIOFSSetattr;

typedef struct VirtIOFSOpen {
    /* in */
    int access;                 /* O_RDONLY, O_WRONLY or O_RDWR */
    bool append;
    bool truncate;
    bool exclusive;             /* when creating */
    bool kill_suidgid;          /* when truncating */
    /* out */
    uint64_t fh;
    bool unchanged;             /* since the guest opened it the last time */
} VirtIOFSOpen;

typedef struct VirtIOFSStatfs {
    uint64_t blocks;
    uint64_t bfree;
    uint64_t bavail;
    uint64_t files;
    uint64_t ffree;
    uint32_t bsize;
} VirtIOFSStatfs;

enum {
    VIRTIO_FS_RENAME_NOREPLACE = 1 << 0,
    VIRTIO_FS_RENAME_EXCHANGE  = 1 << 1,
};

enum {
    VIRTIO_FS_XATTR_CREATE  = 1 << 0,
    VIRTIO_FS_XATTR_REPLACE = 1 << 1,
};

enum {
    VIRTIO_FS_FALLOC_KEEP_SIZE  = 1 << 0,
    VIRTIO_FS_FALLOC_PUNCH_HOLE = 1 << 1,
    VIRTIO_FS_FALLOC_ZERO_RANGE = 1 << 4,
};

VirtIOFSHost *virtio_fs_host_new(const VirtIOFSHostConfig *cfg, Error **errp);
/* No other function may be running or be called afterwards */
void virtio_fs_host_free(VirtIOFSHost *fs);
/* Forget all nodes but the shared directory, and close all handles */
void virtio_fs_host_clear(VirtIOFSHost *fs);

/*
 * All functions return 0 or a length, or a negative errno value of the host.
 * A name is one component of a path; other names fail with -EINVAL.
 * Functions that fill in an entry count as one lookup of that node.
 */
int virtio_fs_host_lookup(VirtIOFSHost *fs, uint64_t parent, const char *name,
                          VirtIOFSEntry *e);
void virtio_fs_host_forget(VirtIOFSHost *fs, uint64_t nodeid, uint64_t count);
int virtio_fs_host_getattr(VirtIOFSHost *fs, uint64_t nodeid,
                           VirtIOFSAttr *attr);
int virtio_fs_host_setattr(VirtIOFSHost *fs, uint64_t nodeid,
                           const VirtIOFSSetattr *set, VirtIOFSAttr *attr);
int virtio_fs_host_statfs(VirtIOFSHost *fs, uint64_t nodeid,
                          VirtIOFSStatfs *st);
int virtio_fs_host_syncfs(VirtIOFSHost *fs, uint64_t nodeid);

ssize_t virtio_fs_host_readlink(VirtIOFSHost *fs, uint64_t nodeid,
                                char *buf, size_t size);
int virtio_fs_host_symlink(VirtIOFSHost *fs, uint64_t parent, const char *name,
                           const char *target, const VirtIOFSCreds *creds,
                           VirtIOFSEntry *e);
int virtio_fs_host_mknod(VirtIOFSHost *fs, uint64_t parent, const char *name,
                         uint32_t rdev, const VirtIOFSCreds *creds,
                         VirtIOFSEntry *e);
int virtio_fs_host_mkdir(VirtIOFSHost *fs, uint64_t parent, const char *name,
                         const VirtIOFSCreds *creds, VirtIOFSEntry *e);
int virtio_fs_host_unlink(VirtIOFSHost *fs, uint64_t parent, const char *name,
                          bool dir);
int virtio_fs_host_rename(VirtIOFSHost *fs, uint64_t parent, const char *name,
                          uint64_t newparent, const char *newname,
                          unsigned flags);
int virtio_fs_host_link(VirtIOFSHost *fs, uint64_t nodeid,
                        uint64_t newparent, const char *newname,
                        VirtIOFSEntry *e);

/* Handles.  Those of files and of directories are not interchangeable. */
int virtio_fs_host_open(VirtIOFSHost *fs, uint64_t nodeid, VirtIOFSOpen *o);
int virtio_fs_host_create(VirtIOFSHost *fs, uint64_t parent, const char *name,
                          const VirtIOFSCreds *creds, VirtIOFSOpen *o,
                          VirtIOFSEntry *e);
int virtio_fs_host_opendir(VirtIOFSHost *fs, uint64_t nodeid, uint64_t *fh);
int virtio_fs_host_release(VirtIOFSHost *fs, uint64_t fh);
int virtio_fs_host_fsync(VirtIOFSHost *fs, uint64_t fh);
ssize_t virtio_fs_host_read(VirtIOFSHost *fs, uint64_t fh,
                            const struct iovec *iov, int iovcnt,
                            uint64_t offset);
/* @append: write at the end of the file, wherever it is, if fh was opened so */
ssize_t virtio_fs_host_write(VirtIOFSHost *fs, uint64_t fh,
                             const struct iovec *iov, int iovcnt,
                             uint64_t offset, bool append, bool kill_suidgid);
int virtio_fs_host_fallocate(VirtIOFSHost *fs, uint64_t fh, unsigned mode,
                             uint64_t offset, uint64_t length,
                             bool kill_suidgid);
/* @whence: SEEK_SET, SEEK_CUR, SEEK_END, SEEK_DATA or SEEK_HOLE of the host */
int virtio_fs_host_lseek(VirtIOFSHost *fs, uint64_t fh, int64_t offset,
                         int whence, uint64_t *result);

typedef struct VirtIOFSDirent {
    uint64_t ino;
    uint64_t next;              /* position after this entry */
    uint32_t type;              /* DT_* */
    const char *name;
} VirtIOFSDirent;

/*
 * Call @fn for the entries of a directory from position @pos on, until it
 * returns false or there are no more.  With @entries, each one other than
 * "." and ".." is looked up, and passed to @fn along with its attributes;
 * a lookup is taken back when @fn returns false.
 */
typedef bool VirtIOFSDirentFunc(void *opaque, const VirtIOFSDirent *d,
                                const VirtIOFSEntry *e);
int virtio_fs_host_readdir(VirtIOFSHost *fs, uint64_t fh, uint64_t pos,
                           bool entries, VirtIOFSDirentFunc *fn, void *opaque);

/* With a @size of 0, these return the size of the value or the list */
ssize_t virtio_fs_host_getxattr(VirtIOFSHost *fs, uint64_t nodeid,
                                const char *name, void *value, size_t size);
ssize_t virtio_fs_host_listxattr(VirtIOFSHost *fs, uint64_t nodeid,
                                 char *list, size_t size);
int virtio_fs_host_setxattr(VirtIOFSHost *fs, uint64_t nodeid,
                            const char *name, const void *value, size_t size,
                            unsigned flags);
int virtio_fs_host_removexattr(VirtIOFSHost *fs, uint64_t nodeid,
                               const char *name);

#endif
