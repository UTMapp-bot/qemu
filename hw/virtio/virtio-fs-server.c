/*
 * FUSE server of the built-in virtio-fs device
 *
 * Takes requests of the FUSE protocol apart and puts the replies together.
 * What they ask for is done by the host side, see virtio-fs-host.h.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <dirent.h>
#include "qemu/atomic.h"
#include "qemu/bswap.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "standard-headers/linux/fuse.h"
#include "trace.h"
#include "virtio-fs-server.h"

/* The first version with all the fields that are used here (Linux 5.4) */
#define MIN_MINOR_VERSION   31
#define MAX_WRITE           (1 * MiB)
/* Of a request, without the data to write.  An attribute has up to 64 KiB. */
#define MAX_REQUEST         (128 * KiB)
#define MAX_READDIR         (1 * MiB)
#define MAX_XATTR           (64 * KiB)

#define CACHE_AUTO_SECONDS  1
#define CACHE_LONG_SECONDS  86400

/* Values of Linux that differ from the host's, or are missing there */
#define LINUX_O_ACCMODE     03
#define LINUX_O_EXCL        0200
#define LINUX_O_TRUNC       01000
#define LINUX_O_APPEND      02000
#define LINUX_SEEK_DATA     3
#define LINUX_SEEK_HOLE     4

struct VirtIOFSServer {
    VirtIOFSHost *host;
    VirtIOFSCache cache;
    bool in_session;            /* atomic */
    bool big_endian;                  /* the guest is big endian; atomic */
};

/* A request that is read from the start to the end */
typedef struct Reader {
    const uint8_t *pos;
    const uint8_t *end;
    bool big_endian;
    bool error;                 /* it ended early */
} Reader;

/* A reply that is put together in memory */
typedef struct Writer {
    GByteArray *buf;
    bool big_endian;
} Writer;

typedef struct Request {
    VirtIOFSServer *s;
    uint32_t opcode;
    uint64_t unique;
    uint64_t nodeid;
    uint32_t uid;
    uint32_t gid;
    Reader in;
    Writer out;                 /* starts after the header */
    /* Of the buffers in guest memory */
    const struct iovec *out_sg;
    unsigned out_num;
    const struct iovec *in_sg;
    unsigned in_num;
    size_t in_size;
    /* Data that is in guest memory already, following the header */
    size_t direct;
    bool no_reply;
} Request;

/* Errors */

static int linux_errno(int err)
{
    /* The others, up to ERANGE, are the same everywhere */
    static const struct {
        int host;
        int guest;
    } map[] = {
        { EAGAIN, 11 }, { EDEADLK, 35 }, { ENAMETOOLONG, 36 }, { ENOLCK, 37 },
        { ENOSYS, 38 }, { ENOTEMPTY, 39 }, { ELOOP, 40 }, { ENODATA, 61 },
        { EOVERFLOW, 75 }, { EILSEQ, 84 }, { EOPNOTSUPP, 95 },
        { ENOTSUP, 95 }, { ENOBUFS, 105 }, { ETIMEDOUT, 110 }, { ESTALE, 116 },
        { EDQUOT, 122 }, { ECANCELED, 125 },
#ifdef ENOATTR
        { ENOATTR, 61 },
#endif
    };

    for (int i = 0; i < ARRAY_SIZE(map); i++) {
        if (map[i].host == err) {
            return map[i].guest;
        }
    }
    return err > 0 && err <= ERANGE ? err : EIO;
}

/* Reading and writing messages */

static const void *read_bytes(Reader *r, size_t size)
{
    const void *p = r->pos;

    if (r->error || r->end - r->pos < size) {
        r->error = true;
        return NULL;
    }
    r->pos += size;
    return p;
}

static uint32_t read_u32(Reader *r)
{
    const void *p = read_bytes(r, 4);

    return !p ? 0 : r->big_endian ? ldl_be_p(p) : ldl_le_p(p);
}

static uint64_t read_u64(Reader *r)
{
    const void *p = read_bytes(r, 8);

    return !p ? 0 : r->big_endian ? ldq_be_p(p) : ldq_le_p(p);
}

static const char *read_string(Reader *r)
{
    const uint8_t *end = r->error ? NULL
                                  : memchr(r->pos, 0, r->end - r->pos);

    if (!end) {
        r->error = true;
        return "";
    }
    return read_bytes(r, end - r->pos + 1);
}

static void write_bytes(Writer *w, const void *p, size_t size)
{
    g_byte_array_append(w->buf, p, size);
}

static void write_u16(Writer *w, uint16_t value)
{
    uint8_t buf[2];

    w->big_endian ? stw_be_p(buf, value) : stw_le_p(buf, value);
    write_bytes(w, buf, sizeof(buf));
}

static void write_u32(Writer *w, uint32_t value)
{
    uint8_t buf[4];

    w->big_endian ? stl_be_p(buf, value) : stl_le_p(buf, value);
    write_bytes(w, buf, sizeof(buf));
}

static void write_u64(Writer *w, uint64_t value)
{
    uint8_t buf[8];

    w->big_endian ? stq_be_p(buf, value) : stq_le_p(buf, value);
    write_bytes(w, buf, sizeof(buf));
}

static void write_zeroes(Writer *w, size_t size)
{
    size_t len = w->buf->len;

    g_byte_array_set_size(w->buf, len + size);
    memset(w->buf->data + len, 0, size);
}

static uint32_t cache_seconds(VirtIOFSServer *s)
{
    switch (s->cache) {
    case VIRTIO_FS_CACHE_ALWAYS:
        return CACHE_LONG_SECONDS;
    case VIRTIO_FS_CACHE_NEVER:
        return 0;
    default:
        return CACHE_AUTO_SECONDS;
    }
}

/*
 * A write takes the set-user-ID and set-group-ID bits away, but Linux does not
 * expect that, and would go on to use the mode that it has.
 */
static uint32_t attr_seconds(VirtIOFSServer *s, const VirtIOFSAttr *attr)
{
    return S_ISREG(attr->mode) && (attr->mode & (S_ISUID | S_ISGID))
        ? 0 : cache_seconds(s);
}

/* struct fuse_attr */
static void write_attr(Writer *w, const VirtIOFSAttr *attr, uint32_t flags)
{
    write_u64(w, attr->ino);
    write_u64(w, attr->size);
    write_u64(w, attr->blocks);
    write_u64(w, attr->atime.tv_sec);
    write_u64(w, attr->mtime.tv_sec);
    write_u64(w, attr->ctime.tv_sec);
    write_u32(w, attr->atime.tv_nsec);
    write_u32(w, attr->mtime.tv_nsec);
    write_u32(w, attr->ctime.tv_nsec);
    write_u32(w, attr->mode);
    write_u32(w, attr->nlink);
    write_u32(w, attr->uid);
    write_u32(w, attr->gid);
    write_u32(w, attr->rdev);
    write_u32(w, attr->blksize);
    write_u32(w, flags);
}

/* struct fuse_attr_out */
static void write_attr_out(Request *req, const VirtIOFSAttr *attr)
{
    write_u64(&req->out, attr_seconds(req->s, attr));
    write_u32(&req->out, 0);
    write_u32(&req->out, 0);
    write_attr(&req->out, attr, 0);
}

/* struct fuse_entry_out */
static void write_entry(VirtIOFSServer *s, Writer *w, const VirtIOFSEntry *e)
{
    write_u64(w, e->nodeid);
    write_u64(w, 0);                    /* generation */
    write_u64(w, cache_seconds(s));
    write_u64(w, attr_seconds(s, &e->attr));
    write_u32(w, 0);
    write_u32(w, 0);
    write_attr(w, &e->attr, e->submount ? FUSE_ATTR_SUBMOUNT : 0);
}

/* Fail if a request is too short, or if the reply has no place */
static int request_check(Request *req, size_t reply_size)
{
    if (req->in.error) {
        return -EINVAL;
    }
    return req->in_size - sizeof(struct fuse_out_header) < reply_size
        ? -ERANGE : 0;
}

static int reply_entry(Request *req, int ret, const VirtIOFSEntry *e)
{
    if (!ret) {
        write_entry(req->s, &req->out, e);
    }
    return ret;
}

/* Requests */

static int do_init(Request *req)
{
    VirtIOFSServer *s = req->s;
    uint32_t major = read_u32(&req->in);
    uint32_t minor = read_u32(&req->in);
    uint32_t max_readahead = read_u32(&req->in);
    uint64_t offered = read_u32(&req->in);
    uint64_t flags = FUSE_ASYNC_READ | FUSE_ATOMIC_O_TRUNC | FUSE_BIG_WRITES |
                     FUSE_AUTO_INVAL_DATA | FUSE_DO_READDIRPLUS |
                     FUSE_READDIRPLUS_AUTO | FUSE_ASYNC_DIO |
                     FUSE_PARALLEL_DIROPS | FUSE_HANDLE_KILLPRIV_V2 |
                     FUSE_MAX_PAGES | FUSE_CACHE_SYMLINKS | FUSE_SUBMOUNTS |
                     FUSE_INIT_EXT;
    int ret = request_check(req, sizeof(struct fuse_init_out));

    if (ret) {
        return ret;
    }
    if (offered & FUSE_INIT_EXT) {
        offered |= (uint64_t)read_u32(&req->in) << 32;
    }
    if (major < FUSE_KERNEL_VERSION ||
        (major == FUSE_KERNEL_VERSION && minor < MIN_MINOR_VERSION)) {
        return -EPROTO;
    }

    /* The guest did not end the last session if it crashed, for example */
    virtio_fs_host_clear(s->host);

    if (s->cache == VIRTIO_FS_CACHE_NEVER) {
        flags &= ~(FUSE_AUTO_INVAL_DATA | FUSE_CACHE_SYMLINKS);
        flags |= FUSE_DIRECT_IO_ALLOW_MMAP;
    }
    flags &= offered;

    write_u32(&req->out, FUSE_KERNEL_VERSION);
    write_u32(&req->out, FUSE_KERNEL_MINOR_VERSION);
    /* A guest with a later version asks again */
    if (major == FUSE_KERNEL_VERSION) {
        qatomic_set(&s->in_session, true);
        write_u32(&req->out, max_readahead);
        write_u32(&req->out, flags);
        write_u16(&req->out, UINT16_MAX);           /* max_background */
        write_u16(&req->out, UINT16_MAX / 4 * 3);   /* congestion_threshold */
        write_u32(&req->out, MAX_WRITE);
        write_u32(&req->out, 1);                    /* time_gran */
        write_u16(&req->out, MAX_WRITE / 4096);     /* max_pages */
        write_u16(&req->out, 0);                    /* map_alignment */
        write_u32(&req->out, flags >> 32);
    }
    write_zeroes(&req->out, sizeof(struct fuse_init_out) - req->out.buf->len);
    return 0;
}

static int do_destroy(Request *req)
{
    virtio_fs_host_clear(req->s->host);
    qatomic_set(&req->s->in_session, false);
    return 0;
}

static int do_lookup(Request *req)
{
    const char *name = read_string(&req->in);
    VirtIOFSEntry e;
    int ret = request_check(req, sizeof(struct fuse_entry_out));

    if (!ret) {
        ret = virtio_fs_host_lookup(req->s->host, req->nodeid, name, &e);
    }
    return reply_entry(req, ret, &e);
}

static int do_forget(Request *req)
{
    uint64_t count = read_u64(&req->in);

    if (!req->in.error) {
        virtio_fs_host_forget(req->s->host, req->nodeid, count);
    }
    return 0;
}

static int do_batch_forget(Request *req)
{
    uint32_t count = read_u32(&req->in);

    read_u32(&req->in);
    while (count-- && !req->in.error) {
        uint64_t nodeid = read_u64(&req->in);
        uint64_t nlookup = read_u64(&req->in);

        if (!req->in.error) {
            virtio_fs_host_forget(req->s->host, nodeid, nlookup);
        }
    }
    return 0;
}

static int do_getattr(Request *req)
{
    VirtIOFSAttr attr;
    int ret = request_check(req, sizeof(struct fuse_attr_out));

    if (!ret) {
        ret = virtio_fs_host_getattr(req->s->host, req->nodeid, &attr);
    }
    if (!ret) {
        write_attr_out(req, &attr);
    }
    return ret;
}

static struct timespec setattr_time(uint64_t sec, uint32_t nsec, bool now)
{
    return (struct timespec) {
        .tv_sec = sec,
        .tv_nsec = now ? UTIME_NOW : MIN(nsec, NANOSECONDS_PER_SECOND - 1),
    };
}

static int do_setattr(Request *req)
{
    static const struct {
        uint32_t guest;
        unsigned host;
    } map[] = {
        { FATTR_MODE, VIRTIO_FS_SET_MODE },
        { FATTR_UID, VIRTIO_FS_SET_UID },
        { FATTR_GID, VIRTIO_FS_SET_GID },
        { FATTR_SIZE, VIRTIO_FS_SET_SIZE },
        { FATTR_ATIME | FATTR_ATIME_NOW, VIRTIO_FS_SET_ATIME },
        { FATTR_MTIME | FATTR_MTIME_NOW, VIRTIO_FS_SET_MTIME },
        { FATTR_KILL_SUIDGID, VIRTIO_FS_KILL_SUIDGID },
    };
    VirtIOFSSetattr set = { };
    uint64_t atime, mtime;
    uint32_t atimensec, mtimensec;
    uint32_t valid = read_u32(&req->in);
    VirtIOFSAttr attr;
    int ret;

    read_u32(&req->in);
    read_u64(&req->in);             /* fh, any handle of the node will do */
    set.size = read_u64(&req->in);
    read_u64(&req->in);             /* lock_owner */
    atime = read_u64(&req->in);
    mtime = read_u64(&req->in);
    read_u64(&req->in);             /* ctime */
    atimensec = read_u32(&req->in);
    mtimensec = read_u32(&req->in);
    read_u32(&req->in);             /* ctimensec */
    set.mode = read_u32(&req->in);
    read_u32(&req->in);
    set.uid = read_u32(&req->in);
    set.gid = read_u32(&req->in);

    ret = request_check(req, sizeof(struct fuse_attr_out));
    if (ret) {
        return ret;
    }
    for (int i = 0; i < ARRAY_SIZE(map); i++) {
        if (valid & map[i].guest) {
            set.valid |= map[i].host;
        }
    }
    set.atime = setattr_time(atime, atimensec, valid & FATTR_ATIME_NOW);
    set.mtime = setattr_time(mtime, mtimensec, valid & FATTR_MTIME_NOW);

    ret = virtio_fs_host_setattr(req->s->host, req->nodeid, &set, &attr);
    if (!ret) {
        write_attr_out(req, &attr);
    }
    return ret;
}

static int do_readlink(Request *req)
{
    char target[PATH_MAX];
    ssize_t len = virtio_fs_host_readlink(req->s->host, req->nodeid, target,
                                          sizeof(target));

    if (len < 0) {
        return len;
    }
    write_bytes(&req->out, target, len);
    return request_check(req, len);
}

static VirtIOFSCreds request_creds(Request *req, uint32_t mode)
{
    return (VirtIOFSCreds) {
        .uid = req->uid,
        .gid = req->gid,
        .mode = mode,
    };
}

static int do_symlink(Request *req)
{
    const char *name = read_string(&req->in);
    const char *target = read_string(&req->in);
    VirtIOFSCreds creds = request_creds(req, S_IFLNK | 0777);
    VirtIOFSEntry e;
    int ret = request_check(req, sizeof(struct fuse_entry_out));

    if (!ret) {
        ret = virtio_fs_host_symlink(req->s->host, req->nodeid, name, target,
                                     &creds, &e);
    }
    return reply_entry(req, ret, &e);
}

static int do_mknod(Request *req)
{
    /* The guest has applied the umask, as FUSE_DONT_MASK is not in use */
    VirtIOFSCreds creds = request_creds(req, read_u32(&req->in));
    uint32_t rdev = read_u32(&req->in);
    const char *name;
    VirtIOFSEntry e;
    int ret;

    read_u32(&req->in);             /* umask */
    read_u32(&req->in);
    name = read_string(&req->in);
    ret = request_check(req, sizeof(struct fuse_entry_out));
    if (!ret) {
        ret = virtio_fs_host_mknod(req->s->host, req->nodeid, name, rdev,
                                   &creds, &e);
    }
    return reply_entry(req, ret, &e);
}

static int do_mkdir(Request *req)
{
    VirtIOFSCreds creds = request_creds(req, read_u32(&req->in));
    const char *name;
    VirtIOFSEntry e;
    int ret;

    read_u32(&req->in);             /* umask */
    name = read_string(&req->in);
    ret = request_check(req, sizeof(struct fuse_entry_out));
    if (!ret) {
        ret = virtio_fs_host_mkdir(req->s->host, req->nodeid, name, &creds,
                                   &e);
    }
    return reply_entry(req, ret, &e);
}

static int do_unlink(Request *req)
{
    const char *name = read_string(&req->in);

    return request_check(req, 0) ?:
           virtio_fs_host_unlink(req->s->host, req->nodeid, name,
                                 req->opcode == FUSE_RMDIR);
}

static int do_rename(Request *req)
{
    uint64_t newdir = read_u64(&req->in);
    uint32_t flags = 0;
    const char *name, *newname;

    if (req->opcode == FUSE_RENAME2) {
        flags = read_u32(&req->in);
        read_u32(&req->in);
    }
    name = read_string(&req->in);
    newname = read_string(&req->in);
    /* The flags are Linux' */
    return request_check(req, 0) ?:
           virtio_fs_host_rename(req->s->host, req->nodeid, name, newdir,
                                 newname, flags);
}

static int do_link(Request *req)
{
    uint64_t nodeid = read_u64(&req->in);
    const char *newname = read_string(&req->in);
    VirtIOFSEntry e;
    int ret = request_check(req, sizeof(struct fuse_entry_out));

    if (!ret) {
        ret = virtio_fs_host_link(req->s->host, nodeid, req->nodeid, newname,
                                  &e);
    }
    return reply_entry(req, ret, &e);
}

static int read_open_flags(uint32_t flags, uint32_t open_flags,
                           VirtIOFSOpen *o)
{
    static const int access[] = { O_RDONLY, O_WRONLY, O_RDWR };

    if ((flags & LINUX_O_ACCMODE) >= ARRAY_SIZE(access)) {
        return -EINVAL;
    }
    *o = (VirtIOFSOpen) {
        .access = access[flags & LINUX_O_ACCMODE],
        .append = flags & LINUX_O_APPEND,
        .truncate = flags & LINUX_O_TRUNC,
        .exclusive = flags & LINUX_O_EXCL,
        .kill_suidgid = open_flags & FUSE_OPEN_KILL_SUIDGID,
    };
    return 0;
}

/* struct fuse_open_out */
static void write_open_out(Request *req, uint64_t fh, uint32_t flags)
{
    write_u64(&req->out, fh);
    write_u32(&req->out, flags);
    write_u32(&req->out, 0);
}

static void write_file_open_out(Request *req, const VirtIOFSOpen *o)
{
    uint32_t flags = 0;

    switch (req->s->cache) {
    case VIRTIO_FS_CACHE_ALWAYS:
        flags = FOPEN_KEEP_CACHE;
        break;
    case VIRTIO_FS_CACHE_NEVER:
        flags = FOPEN_DIRECT_IO;
        break;
    case VIRTIO_FS_CACHE_AUTO:
        flags = o->unchanged ? FOPEN_KEEP_CACHE : 0;
        break;
    }
    write_open_out(req, o->fh, flags);
}

static int do_open(Request *req)
{
    uint32_t flags = read_u32(&req->in);
    uint32_t open_flags = read_u32(&req->in);
    VirtIOFSOpen o;
    int ret = request_check(req, sizeof(struct fuse_open_out)) ?:
              read_open_flags(flags, open_flags, &o) ?:
              virtio_fs_host_open(req->s->host, req->nodeid, &o);

    if (!ret) {
        write_file_open_out(req, &o);
    }
    return ret;
}

static int do_create(Request *req)
{
    uint32_t flags = read_u32(&req->in);
    VirtIOFSCreds creds = request_creds(req, read_u32(&req->in));
    uint32_t open_flags;
    const char *name;
    VirtIOFSEntry e;
    VirtIOFSOpen o;
    int ret;

    read_u32(&req->in);             /* umask */
    open_flags = read_u32(&req->in);
    name = read_string(&req->in);
    ret = request_check(req, sizeof(struct fuse_entry_out) +
                             sizeof(struct fuse_open_out)) ?:
          read_open_flags(flags, open_flags, &o) ?:
          virtio_fs_host_create(req->s->host, req->nodeid, name, &creds, &o,
                                &e);
    ret = reply_entry(req, ret, &e);
    if (!ret) {
        write_file_open_out(req, &o);
    }
    return ret;
}

static int do_opendir(Request *req)
{
    uint64_t fh;
    int ret = request_check(req, sizeof(struct fuse_open_out)) ?:
              virtio_fs_host_opendir(req->s->host, req->nodeid, &fh);

    if (!ret) {
        write_open_out(req, fh, req->s->cache == VIRTIO_FS_CACHE_ALWAYS
                                ? FOPEN_KEEP_CACHE | FOPEN_CACHE_DIR : 0);
    }
    return ret;
}

static int do_release(Request *req)
{
    uint64_t fh = read_u64(&req->in);

    return request_check(req, 0) ?: virtio_fs_host_release(req->s->host, fh);
}

static int do_fsync(Request *req)
{
    uint64_t fh = read_u64(&req->in);

    return request_check(req, 0) ?: virtio_fs_host_fsync(req->s->host, fh);
}

static int do_read(Request *req)
{
    uint64_t fh = read_u64(&req->in);
    uint64_t offset = read_u64(&req->in);
    uint32_t size = read_u32(&req->in);
    g_autofree struct iovec *iov = NULL;
    unsigned iovcnt;
    ssize_t len;
    int ret = request_check(req, 0);

    if (ret) {
        return ret;
    }
    size = MIN(size, req->in_size - sizeof(struct fuse_out_header));
    iov = g_new(struct iovec, req->in_num);
    iovcnt = iov_copy(iov, req->in_num, req->in_sg, req->in_num,
                      sizeof(struct fuse_out_header), size);
    if (!iovcnt || offset > INT64_MAX) {
        return iovcnt ? -EINVAL : 0;
    }
    len = virtio_fs_host_read(req->s->host, fh, iov, iovcnt, offset);
    if (len < 0) {
        return len;
    }
    req->direct = len;
    return 0;
}

static int do_write(Request *req)
{
    uint64_t fh = read_u64(&req->in);
    uint64_t offset = read_u64(&req->in);
    uint32_t size = read_u32(&req->in);
    uint32_t write_flags = read_u32(&req->in);
    uint32_t flags;
    g_autofree struct iovec *iov = NULL;
    unsigned iovcnt;
    ssize_t len = 0;
    int ret;

    read_u64(&req->in);             /* lock_owner */
    flags = read_u32(&req->in);
    ret = request_check(req, sizeof(struct fuse_write_out));
    if (ret) {
        return ret;
    }
    if (offset > INT64_MAX) {
        return -EFBIG;
    }
    iov = g_new(struct iovec, req->out_num);
    iovcnt = iov_copy(iov, req->out_num, req->out_sg, req->out_num,
                      sizeof(struct fuse_in_header) +
                      sizeof(struct fuse_write_in), size);
    if (iov_size(iov, iovcnt) != size) {
        return -EINVAL;
    }
    if (size) {
        /* What is written back from the page cache has its place already */
        len = virtio_fs_host_write(req->s->host, fh, iov, iovcnt, offset,
                                   (flags & LINUX_O_APPEND) &&
                                   !(write_flags & FUSE_WRITE_CACHE),
                                   write_flags & FUSE_WRITE_KILL_SUIDGID);
    }
    if (len < 0) {
        return len;
    }
    write_u32(&req->out, len);
    write_u32(&req->out, 0);
    return 0;
}

static int do_statfs(Request *req)
{
    VirtIOFSStatfs st;
    int ret = request_check(req, sizeof(struct fuse_kstatfs)) ?:
              virtio_fs_host_statfs(req->s->host, req->nodeid, &st);

    if (!ret) {
        write_u64(&req->out, st.blocks);
        write_u64(&req->out, st.bfree);
        write_u64(&req->out, st.bavail);
        write_u64(&req->out, st.files);
        write_u64(&req->out, st.ffree);
        write_u32(&req->out, st.bsize);
        write_u32(&req->out, 255);              /* namelen */
        write_u32(&req->out, st.bsize);         /* frsize */
        write_zeroes(&req->out,
                     sizeof(struct fuse_kstatfs) - req->out.buf->len);
    }
    return ret;
}

static int do_syncfs(Request *req)
{
    return virtio_fs_host_syncfs(req->s->host, req->nodeid);
}

typedef struct ReaddirState {
    VirtIOFSServer *s;
    Writer *out;
    size_t size;
    bool plus;
} ReaddirState;

/* struct fuse_dirent, or struct fuse_direntplus */
static bool readdir_entry(void *opaque, const VirtIOFSDirent *d,
                          const VirtIOFSEntry *e)
{
    ReaddirState *state = opaque;
    Writer *w = state->out;
    size_t name_len = strlen(d->name);
    size_t size = QEMU_ALIGN_UP(sizeof(struct fuse_dirent) + name_len, 8);

    if (state->plus) {
        size += sizeof(struct fuse_entry_out);
    }
    if (w->buf->len + size > state->size) {
        return false;
    }

    if (e) {
        write_entry(state->s, w, e);
    } else if (state->plus) {
        /* A node ID of 0 means that there was no lookup */
        write_zeroes(w, sizeof(struct fuse_entry_out));
    }
    write_u64(w, d->ino);
    write_u64(w, d->next);
    write_u32(w, name_len);
    write_u32(w, d->type);
    write_bytes(w, d->name, name_len);
    write_zeroes(w, QEMU_ALIGN_UP(w->buf->len, 8) - w->buf->len);
    return true;
}

static int do_readdir(Request *req)
{
    uint64_t fh = read_u64(&req->in);
    uint64_t offset = read_u64(&req->in);
    uint32_t size = read_u32(&req->in);
    ReaddirState state = {
        .s = req->s,
        .out = &req->out,
        .size = MIN(size, MIN(MAX_READDIR, req->in_size -
                                           sizeof(struct fuse_out_header))),
        .plus = req->opcode == FUSE_READDIRPLUS,
    };

    return request_check(req, 0) ?:
           virtio_fs_host_readdir(req->s->host, fh, offset, state.plus,
                                  readdir_entry, &state);
}

static int do_setxattr(Request *req)
{
    uint32_t size = read_u32(&req->in);
    uint32_t flags = read_u32(&req->in);
    const char *name = read_string(&req->in);
    const void *value = read_bytes(&req->in, size);

    /* The flags are Linux' */
    return request_check(req, 0) ?:
           virtio_fs_host_setxattr(req->s->host, req->nodeid, name, value,
                                   size, flags);
}

static int do_getxattr(Request *req)
{
    uint32_t size = read_u32(&req->in);
    bool list = req->opcode == FUSE_LISTXATTR;
    g_autofree void *value = NULL;
    const char *name;
    ssize_t len;
    int ret;

    read_u32(&req->in);
    name = list ? NULL : read_string(&req->in);
    ret = request_check(req, size ? 0 : sizeof(struct fuse_getxattr_out));
    if (ret) {
        return ret;
    }
    size = MIN(size, MAX_XATTR);
    value = g_malloc(size);
    len = list ? virtio_fs_host_listxattr(req->s->host, req->nodeid, value,
                                          size)
               : virtio_fs_host_getxattr(req->s->host, req->nodeid, name,
                                         value, size);
    if (len < 0) {
        return len;
    }
    if (size) {
        write_bytes(&req->out, value, len);
        return request_check(req, len);
    }
    write_u32(&req->out, len);
    write_u32(&req->out, 0);
    return 0;
}

static int do_removexattr(Request *req)
{
    const char *name = read_string(&req->in);

    return request_check(req, 0) ?:
           virtio_fs_host_removexattr(req->s->host, req->nodeid, name);
}

static int do_fallocate(Request *req)
{
    uint64_t fh = read_u64(&req->in);
    uint64_t offset = read_u64(&req->in);
    uint64_t length = read_u64(&req->in);
    uint32_t mode = read_u32(&req->in);

    /* The mode is Linux'.  There is no flag for the privileges. */
    return request_check(req, 0) ?:
           virtio_fs_host_fallocate(req->s->host, fh, mode, offset, length,
                                    req->uid != 0);
}

static int do_lseek(Request *req)
{
    uint64_t fh = read_u64(&req->in);
    uint64_t offset = read_u64(&req->in);
    uint32_t whence = read_u32(&req->in);
    uint64_t result;
    int ret = request_check(req, sizeof(uint64_t));

    if (ret) {
        return ret;
    }
    switch (whence) {
    case SEEK_SET:
    case SEEK_CUR:
    case SEEK_END:
        break;
    case LINUX_SEEK_DATA:
        whence = SEEK_DATA;
        break;
    case LINUX_SEEK_HOLE:
        whence = SEEK_HOLE;
        break;
    default:
        return -EINVAL;
    }
    ret = virtio_fs_host_lseek(req->s->host, fh, offset, whence, &result);
    if (!ret) {
        write_u64(&req->out, result);
    }
    return ret;
}

/*
 * Linux does not send a request again that got ENOSYS.  FUSE_FLUSH is not here
 * for this reason: closing a file has no effect that would need it.
 */
static int (*const handlers[])(Request *req) = {
    [FUSE_LOOKUP] = do_lookup,
    [FUSE_FORGET] = do_forget,
    [FUSE_GETATTR] = do_getattr,
    [FUSE_SETATTR] = do_setattr,
    [FUSE_READLINK] = do_readlink,
    [FUSE_SYMLINK] = do_symlink,
    [FUSE_MKNOD] = do_mknod,
    [FUSE_MKDIR] = do_mkdir,
    [FUSE_UNLINK] = do_unlink,
    [FUSE_RMDIR] = do_unlink,
    [FUSE_RENAME] = do_rename,
    [FUSE_LINK] = do_link,
    [FUSE_OPEN] = do_open,
    [FUSE_READ] = do_read,
    [FUSE_WRITE] = do_write,
    [FUSE_STATFS] = do_statfs,
    [FUSE_RELEASE] = do_release,
    [FUSE_FSYNC] = do_fsync,
    [FUSE_SETXATTR] = do_setxattr,
    [FUSE_GETXATTR] = do_getxattr,
    [FUSE_LISTXATTR] = do_getxattr,
    [FUSE_REMOVEXATTR] = do_removexattr,
    [FUSE_INIT] = do_init,
    [FUSE_OPENDIR] = do_opendir,
    [FUSE_READDIR] = do_readdir,
    [FUSE_RELEASEDIR] = do_release,
    [FUSE_FSYNCDIR] = do_fsync,
    [FUSE_CREATE] = do_create,
    [FUSE_DESTROY] = do_destroy,
    [FUSE_BATCH_FORGET] = do_batch_forget,
    [FUSE_FALLOCATE] = do_fallocate,
    [FUSE_READDIRPLUS] = do_readdir,
    [FUSE_RENAME2] = do_rename,
    [FUSE_LSEEK] = do_lseek,
    [FUSE_SYNCFS] = do_syncfs,
};

/* Copy the header, and return whether the guest has the other endianness */
static bool request_header(const struct iovec *out_sg, unsigned out_num,
                           struct fuse_in_header *hdr, bool *big_endian)
{
    if (iov_to_buf(out_sg, out_num, 0, hdr, sizeof(*hdr)) != sizeof(*hdr)) {
        return false;
    }
    if (hdr->opcode == cpu_to_be32(FUSE_INIT)) {
        *big_endian = true;
    } else if (hdr->opcode == cpu_to_le32(FUSE_INIT)) {
        *big_endian = false;
    }
    return true;
}

bool virtio_fs_server_starts_session(const struct iovec *out_sg,
                                     unsigned out_num)
{
    struct fuse_in_header hdr;
    bool big_endian;

    return request_header(out_sg, out_num, &hdr, &big_endian) &&
           (hdr.opcode == cpu_to_be32(FUSE_INIT) ||
            hdr.opcode == cpu_to_le32(FUSE_INIT));
}

static size_t reply(const struct iovec *in_sg, unsigned in_num, bool big_endian,
                    uint64_t unique, int err, const GByteArray *data,
                    size_t direct)
{
    g_autoptr(GByteArray) buf = g_byte_array_sized_new(256);
    Writer w = { .buf = buf, .big_endian = big_endian };
    size_t len = sizeof(struct fuse_out_header) + data->len + direct;

    write_u32(&w, len);
    write_u32(&w, -err);
    write_u64(&w, unique);
    write_bytes(&w, data->data, data->len);
    iov_from_buf(in_sg, in_num, 0, buf->data, buf->len);
    trace_virtio_fs_reply(unique, err, len);
    return len;
}

size_t virtio_fs_server_reject(const struct iovec *out_sg, unsigned out_num,
                               const struct iovec *in_sg, unsigned in_num,
                               int err)
{
    g_autoptr(GByteArray) empty = g_byte_array_new();
    struct fuse_in_header hdr;
    bool big_endian = false;

    if (iov_size(in_sg, in_num) < sizeof(struct fuse_out_header) ||
        !request_header(out_sg, out_num, &hdr, &big_endian)) {
        return 0;
    }
    return reply(in_sg, in_num, big_endian, big_endian ? be64_to_cpu(hdr.unique)
                                           : le64_to_cpu(hdr.unique),
                 linux_errno(err), empty, 0);
}

size_t virtio_fs_server_handle(VirtIOFSServer *s,
                               const struct iovec *out_sg, unsigned out_num,
                               const struct iovec *in_sg, unsigned in_num)
{
    g_autoptr(GByteArray) data = NULL;
    g_autofree uint8_t *buf = NULL;
    size_t size = iov_size(out_sg, out_num);
    struct fuse_in_header hdr;
    bool big_endian = qatomic_read(&s->big_endian);
    int ret;

    if (!request_header(out_sg, out_num, &hdr, &big_endian)) {
        return 0;
    }

    Request req = {
        .s = s,
        .in = { .pos = (void *)&hdr, .end = (void *)(&hdr + 1),
                .big_endian = big_endian },
        .out_sg = out_sg,
        .out_num = out_num,
        .in_sg = in_sg,
        .in_num = in_num,
        .in_size = iov_size(in_sg, in_num),
    };
    read_u32(&req.in);              /* len */
    req.opcode = read_u32(&req.in);
    req.unique = read_u64(&req.in);
    req.nodeid = read_u64(&req.in);
    req.uid = read_u32(&req.in);
    req.gid = read_u32(&req.in);
    trace_virtio_fs_request(req.opcode, req.unique, req.nodeid);

    /* The guest may change the request, but not this copy of it */
    size -= sizeof(hdr);
    if (req.opcode == FUSE_WRITE) {
        size = MIN(size, sizeof(struct fuse_write_in));
    }
    if (size <= MAX_REQUEST) {
        buf = g_malloc(size + 1);   /* not NULL if there is nothing to copy */
        size = iov_to_buf(out_sg, out_num, sizeof(hdr), buf, size);
        req.in.pos = buf;
        req.in.end = buf + size;
    }
    data = g_byte_array_sized_new(256);
    req.out = (Writer) { .buf = data, .big_endian = big_endian };

    if (req.opcode == FUSE_FORGET || req.opcode == FUSE_BATCH_FORGET) {
        if (qatomic_read(&s->in_session)) {
            handlers[req.opcode](&req);
        }
        return 0;
    }
    if (req.in_size < sizeof(struct fuse_out_header)) {
        return 0;
    }

    if (!buf) {
        ret = -E2BIG;
    } else if (req.opcode >= ARRAY_SIZE(handlers) || !handlers[req.opcode]) {
        ret = -ENOSYS;
    } else if (!qatomic_read(&s->in_session) && req.opcode != FUSE_INIT) {
        ret = -EIO;
    } else {
        if (req.opcode == FUSE_INIT) {
            qatomic_set(&s->big_endian, big_endian);
        }
        ret = handlers[req.opcode](&req);
    }
    if (ret) {
        g_byte_array_set_size(data, 0);
        req.direct = 0;
    }
    return reply(in_sg, in_num, big_endian, req.unique,
                 ret ? linux_errno(-ret) : 0, data, req.direct);
}

bool virtio_fs_server_in_session(VirtIOFSServer *s)
{
    return qatomic_read(&s->in_session);
}

void virtio_fs_server_reset(VirtIOFSServer *s)
{
    virtio_fs_host_clear(s->host);
    qatomic_set(&s->in_session, false);
    qatomic_set(&s->big_endian, false);
}

VirtIOFSServer *virtio_fs_server_new(const VirtIOFSHostConfig *cfg,
                                     VirtIOFSCache cache, Error **errp)
{
    VirtIOFSHost *host = virtio_fs_host_new(cfg, errp);
    VirtIOFSServer *s;

    if (!host) {
        return NULL;
    }
    s = g_new0(VirtIOFSServer, 1);
    s->host = host;
    s->cache = cache;
    return s;
}

void virtio_fs_server_free(VirtIOFSServer *s)
{
    if (s) {
        virtio_fs_host_free(s->host);
        g_free(s);
    }
}
