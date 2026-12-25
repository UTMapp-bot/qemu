/*
 * Tests of the FUSE server of the built-in virtio-fs device
 *
 * They send what a guest's kernel would not.  The shared directory is next to
 * a file, "secret", that no request may reach.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <glib/gstdio.h>
#include <dirent.h>
#include <sys/xattr.h>
#include "qemu/bswap.h"
#include "qemu/thread.h"
#include "qapi/error.h"
#include "standard-headers/linux/fuse.h"
#include "../../hw/virtio/virtio-fs-server.h"

#define ROOT 1
#define L_EPERM 1
#define L_ENOENT 2
#define L_EIO 5
#define L_EBADF 9
#define L_EEXIST 17
#define L_ENOTDIR 20
#define L_EISDIR 21
#define L_EINVAL 22
#define L_EROFS 30
#define L_ERANGE 34
#define L_ENOSYS 38
#define L_ENODATA 61
#define L_EOPNOTSUPP 95
#define L_ESTALE 116

#define L_O_CREAT_EXCL 0200
#define L_O_TRUNC 01000
#define L_O_APPEND 02000

typedef struct Fixture {
    char *dir;
    char *share;
    char *secret;
    VirtIOFSServer *s;
    bool big_endian;
    uint8_t out[1 * 1024 * 1024 + 4096];
    size_t out_len;             /* without the header */
    unsigned iterations;
} Fixture;

/* A request, as a sequence of integers, strings and data */
typedef struct Msg {
    Fixture *f;
    GByteArray *buf;
} Msg;

static void put32(Msg *m, uint32_t v)
{
    v = m->f->big_endian ? cpu_to_be32(v) : cpu_to_le32(v);
    g_byte_array_append(m->buf, (void *)&v, 4);
}

static void put64(Msg *m, uint64_t v)
{
    v = m->f->big_endian ? cpu_to_be64(v) : cpu_to_le64(v);
    g_byte_array_append(m->buf, (void *)&v, 8);
}

static void put_str(Msg *m, const char *s)
{
    g_byte_array_append(m->buf, (const void *)s, strlen(s) + 1);
}

/* Offsets are from the end of the header, which has negative ones */
static uint32_t get32(Fixture *f, ssize_t offset)
{
    const void *p = f->out + sizeof(struct fuse_out_header) + offset;

    g_assert_cmpint(offset + 4, <=, (ssize_t)f->out_len);
    return f->big_endian ? ldl_be_p(p) : ldl_le_p(p);
}

static uint64_t get64(Fixture *f, ssize_t offset)
{
    const void *p = f->out + sizeof(struct fuse_out_header) + offset;

    g_assert_cmpint(offset + 8, <=, (ssize_t)f->out_len);
    return f->big_endian ? ldq_be_p(p) : ldq_le_p(p);
}

static Msg msg(Fixture *f, uint32_t opcode, uint64_t nodeid)
{
    Msg m = { .f = f, .buf = g_byte_array_new() };

    put32(&m, 0);
    put32(&m, opcode);
    put64(&m, 0x1234);
    put64(&m, nodeid);
    put32(&m, 1000);            /* uid */
    put32(&m, 1000);            /* gid */
    put32(&m, 1);
    put32(&m, 0);
    return m;
}

/* Send a request, and return the error in the reply as a positive number */
static int send_sized(Msg *m, size_t reply_size)
{
    Fixture *f = m->f;
    size_t len = m->buf->len;
    /* In pieces, and on the heap for the sanitizer to see its bounds */
    g_autofree uint8_t *req = g_memdup2(m->buf->data, len);
    size_t split = MIN(len, 40);
    struct iovec out_sg[2] = {
        { req, split }, { req + split, len - split },
    };
    g_autofree uint8_t *reply = g_malloc(reply_size);
    struct iovec in_sg[2] = {
        { reply, MIN(reply_size, 16) },
        { reply + MIN(reply_size, 16), reply_size - MIN(reply_size, 16) },
    };
    size_t ret;

    memset(reply, 0xaa, reply_size);
    ret = virtio_fs_server_handle(f->s, out_sg, 2, in_sg, 2);
    g_byte_array_unref(m->buf);
    g_assert_cmpint(ret, <=, reply_size);
    if (!ret) {
        f->out_len = 0;
        return -1;
    }
    memcpy(f->out, reply, ret);
    f->out_len = ret;
    g_assert_cmpint(get32(f, -16), ==, ret);
    g_assert_cmphex(get64(f, -8), ==, 0x1234);
    f->out_len = ret - sizeof(struct fuse_out_header);
    return -(int32_t)get32(f, -12);
}

static int send_msg(Msg m)
{
    return send_sized(&m, sizeof(m.f->out));
}

static int fs_init(Fixture *f)
{
    Msg m = msg(f, FUSE_INIT, 0);

    put32(&m, FUSE_KERNEL_VERSION);
    put32(&m, 38);
    put32(&m, 128 * 1024);
    put32(&m, UINT32_MAX);
    put32(&m, UINT32_MAX);
    for (int i = 0; i < 11; i++) {
        put32(&m, 0);
    }
    return send_msg(m);
}

static int fs_name(Fixture *f, uint32_t opcode, uint64_t dir, const char *name)
{
    Msg m = msg(f, opcode, dir);

    put_str(&m, name);
    return send_msg(m);
}

static int fs_lookup(Fixture *f, uint64_t dir, const char *name, uint64_t *node)
{
    int err = fs_name(f, FUSE_LOOKUP, dir, name);

    if (!err && node) {
        *node = get64(f, 0);
    }
    return err;
}

static int fs_mkdir(Fixture *f, uint64_t dir, const char *name, uint64_t *node)
{
    Msg m = msg(f, FUSE_MKDIR, dir);
    int err;

    put32(&m, 0755);
    put32(&m, 0);
    put_str(&m, name);
    err = send_msg(m);
    if (!err && node) {
        *node = get64(f, 0);
    }
    return err;
}

static int fs_mknod(Fixture *f, uint64_t dir, const char *name, uint32_t mode,
                    uint32_t rdev, uint64_t *node)
{
    Msg m = msg(f, FUSE_MKNOD, dir);
    int err;

    put32(&m, mode);
    put32(&m, rdev);
    put32(&m, 0);
    put32(&m, 0);
    put_str(&m, name);
    err = send_msg(m);
    if (!err && node) {
        *node = get64(f, 0);
    }
    return err;
}

static int fs_symlink(Fixture *f, uint64_t dir, const char *name,
                      const char *target, uint64_t *node)
{
    Msg m = msg(f, FUSE_SYMLINK, dir);
    int err;

    put_str(&m, name);
    put_str(&m, target);
    err = send_msg(m);
    if (!err && node) {
        *node = get64(f, 0);
    }
    return err;
}

static int fs_create(Fixture *f, uint64_t dir, const char *name,
                     uint32_t flags, uint64_t *node, uint64_t *fh)
{
    Msg m = msg(f, FUSE_CREATE, dir);
    int err;

    put32(&m, flags);
    put32(&m, S_IFREG | 0644);
    put32(&m, 0);
    put32(&m, 0);
    put_str(&m, name);
    err = send_msg(m);
    if (!err) {
        *node = get64(f, 0);
        *fh = get64(f, sizeof(struct fuse_entry_out));
    }
    return err;
}

static int fs_open(Fixture *f, uint32_t opcode, uint64_t node, uint32_t flags,
                   uint64_t *fh)
{
    Msg m = msg(f, opcode, node);
    int err;

    put32(&m, flags);
    put32(&m, 0);
    err = send_msg(m);
    if (!err) {
        *fh = get64(f, 0);
    }
    return err;
}

static int fs_release(Fixture *f, uint32_t opcode, uint64_t fh)
{
    Msg m = msg(f, opcode, 0);

    put64(&m, fh);
    put64(&m, 0);
    put64(&m, 0);
    return send_msg(m);
}

static int fs_read(Fixture *f, uint32_t opcode, uint64_t fh, uint64_t offset,
                   uint32_t size)
{
    Msg m = msg(f, opcode, 0);

    put64(&m, fh);
    put64(&m, offset);
    put32(&m, size);
    put32(&m, 0);
    put64(&m, 0);
    put64(&m, 0);
    return send_msg(m);
}

static int fs_write(Fixture *f, uint64_t fh, uint64_t offset, const char *data,
                    uint32_t size, uint32_t flags)
{
    Msg m = msg(f, FUSE_WRITE, 0);

    put64(&m, fh);
    put64(&m, offset);
    put32(&m, size);
    put32(&m, 0);
    put64(&m, 0);
    put32(&m, flags);
    put32(&m, 0);
    g_byte_array_append(m.buf, (const void *)data, strlen(data));
    return send_msg(m);
}

static int fs_rename(Fixture *f, uint64_t dir, const char *name,
                     uint64_t newdir, const char *newname, uint32_t flags)
{
    Msg m = msg(f, FUSE_RENAME2, dir);

    put64(&m, newdir);
    put32(&m, flags);
    put32(&m, 0);
    put_str(&m, name);
    put_str(&m, newname);
    return send_msg(m);
}

static int fs_link(Fixture *f, uint64_t node, uint64_t dir, const char *name)
{
    Msg m = msg(f, FUSE_LINK, dir);

    put64(&m, node);
    put_str(&m, name);
    return send_msg(m);
}

static int fs_getattr(Fixture *f, uint64_t node)
{
    Msg m = msg(f, FUSE_GETATTR, node);

    put64(&m, 0);
    put64(&m, 0);
    return send_msg(m);
}

/* Offsets into the replies of LOOKUP and GETATTR */
#define ENTRY_ATTR(field) \
    (offsetof(struct fuse_entry_out, attr) + offsetof(struct fuse_attr, field))
#define ATTR(field) \
    (offsetof(struct fuse_attr_out, attr) + offsetof(struct fuse_attr, field))

static int fs_setattr(Fixture *f, uint64_t node, uint32_t valid, uint64_t size,
                      uint32_t mode, uint32_t uid, uint32_t gid)
{
    Msg m = msg(f, FUSE_SETATTR, node);

    put32(&m, valid);
    put32(&m, 0);
    put64(&m, 0);
    put64(&m, size);
    for (int i = 0; i < 4; i++) {
        put64(&m, 0);
    }
    for (int i = 0; i < 3; i++) {
        put32(&m, 0);
    }
    put32(&m, mode);
    put32(&m, 0);
    put32(&m, uid);
    put32(&m, gid);
    put32(&m, 0);
    return send_msg(m);
}

static int fs_setxattr(Fixture *f, uint64_t node, const char *name,
                       const char *value)
{
    Msg m = msg(f, FUSE_SETXATTR, node);

    put32(&m, strlen(value));
    put32(&m, 0);
    put_str(&m, name);
    g_byte_array_append(m.buf, (const void *)value, strlen(value));
    return send_msg(m);
}

static int fs_getxattr(Fixture *f, uint32_t opcode, uint64_t node,
                       const char *name, uint32_t size)
{
    Msg m = msg(f, opcode, node);

    put32(&m, size);
    put32(&m, 0);
    if (name) {
        put_str(&m, name);
    }
    return send_msg(m);
}

static void open_server(Fixture *f, bool readonly)
{
    VirtIOFSHostConfig cfg = { .path = f->share, .readonly = readonly };

    virtio_fs_server_free(f->s);
    f->s = virtio_fs_server_new(&cfg, VIRTIO_FS_CACHE_AUTO, &error_abort);
    g_assert_cmpint(fs_init(f), ==, 0);
}

static void setup(Fixture *f, gconstpointer data)
{
    f->big_endian = GPOINTER_TO_INT(data);
    f->dir = g_dir_make_tmp("test-virtio-fs-XXXXXX", NULL);
    g_assert_nonnull(f->dir);
    f->share = g_build_filename(f->dir, "share", NULL);
    f->secret = g_build_filename(f->dir, "secret", NULL);
    g_assert_cmpint(g_mkdir(f->share, 0700), ==, 0);
    g_assert_true(g_file_set_contents(f->secret, "secret", -1, NULL));
    open_server(f, false);
}

static void remove_tree(const char *path)
{
    GDir *dir = g_file_test(path, G_FILE_TEST_IS_SYMLINK)
        ? NULL : g_dir_open(path, 0, NULL);
    const char *name;

    while (dir && (name = g_dir_read_name(dir))) {
        g_autofree char *child = g_build_filename(path, name, NULL);

        remove_tree(child);
    }
    if (dir) {
        g_dir_close(dir);
    }
    g_remove(path);
}

static void check_secret(Fixture *f)
{
    g_autofree char *contents = NULL;
    struct stat st;

    g_assert_true(g_file_get_contents(f->secret, &contents, NULL, NULL));
    g_assert_cmpstr(contents, ==, "secret");
    g_assert_cmpint(stat(f->secret, &st), ==, 0);
    g_assert_cmpint(st.st_nlink, ==, 1);
#ifdef CONFIG_DARWIN
    g_assert_cmpint(getxattr(f->secret, "user.virtfs.mode", NULL, 0, 0, 0),
                    ==, -1);
    g_assert_cmpint(getxattr(f->secret, "user.evil", NULL, 0, 0, 0), ==, -1);
#endif
}

static void teardown(Fixture *f, gconstpointer data)
{
    check_secret(f);
    virtio_fs_server_free(f->s);
    remove_tree(f->dir);
    g_free(f->dir);
    g_free(f->share);
    g_free(f->secret);
}

static void test_basic(Fixture *f, gconstpointer data)
{
    uint64_t dir, node, fh;

    g_assert_cmpint(fs_mkdir(f, ROOT, "dir", &dir), ==, 0);
    g_assert_cmpint(fs_mkdir(f, ROOT, "dir", NULL), ==, L_EEXIST);
    g_assert_cmpint(fs_create(f, dir, "file", 2, &node, &fh), ==, 0);
    g_assert_cmpint(fs_write(f, fh, 0, "hello", 5, 2), ==, 0);
    g_assert_cmpint(get32(f, 0), ==, 5);
    g_assert_cmpint(fs_read(f, FUSE_READ, fh, 1, 100), ==, 0);
    g_assert_cmpint(f->out_len, ==, 4);
    g_assert_cmpmem(f->out + 16, 4, "ello", 4);
    g_assert_cmpint(fs_getattr(f, node), ==, 0);
    g_assert_cmpint(get64(f, ATTR(size)), ==, 5);
    g_assert_cmpint(get32(f, ATTR(uid)), ==, 1000);
    g_assert_cmpint(get32(f, ATTR(gid)), ==, 1000);
    g_assert_cmpint(get32(f, ATTR(mode)), ==, S_IFREG | 0644);
    g_assert_cmpint(fs_release(f, FUSE_RELEASE, fh), ==, 0);
    g_assert_cmpint(fs_release(f, FUSE_RELEASE, fh), ==, L_EBADF);
    g_assert_cmpint(fs_read(f, FUSE_READ, fh, 0, 1), ==, L_EBADF);
    g_assert_cmpint(fs_name(f, FUSE_UNLINK, ROOT, "dir"), ==, L_EISDIR);
    g_assert_cmpint(fs_name(f, FUSE_RMDIR, dir, "file"), ==, L_ENOTDIR);
    g_assert_cmpint(fs_name(f, FUSE_UNLINK, dir, "file"), ==, 0);
    g_assert_cmpint(fs_name(f, FUSE_RMDIR, ROOT, "dir"), ==, 0);
    g_assert_cmpint(fs_lookup(f, ROOT, "dir", NULL), ==, L_ENOENT);
}

/* No name with a slash, and neither "." nor "..", in any request */
static void test_names(Fixture *f, gconstpointer data)
{
    static const char *const names[] = {
        "", ".", "..", "/", "../secret", "./x", "x/", "/etc/passwd",
        "sub/../../secret",
    };
    uint64_t dir, node, fh;

    g_assert_cmpint(fs_mkdir(f, ROOT, "sub", &dir), ==, 0);
    g_assert_cmpint(fs_mknod(f, ROOT, "file", S_IFREG | 0644, 0, &node), ==,
                    0);
    for (int i = 0; i < G_N_ELEMENTS(names); i++) {
        const char *n = names[i];
        uint64_t unused;

        g_assert_cmpint(fs_lookup(f, ROOT, n, NULL), ==, L_EINVAL);
        g_assert_cmpint(fs_mkdir(f, ROOT, n, NULL), ==, L_EINVAL);
        g_assert_cmpint(fs_mknod(f, ROOT, n, S_IFREG, 0, NULL), ==, L_EINVAL);
        g_assert_cmpint(fs_symlink(f, ROOT, n, "x", NULL), ==, L_EINVAL);
        g_assert_cmpint(fs_create(f, ROOT, n, 2, &unused, &fh), ==, L_EINVAL);
        g_assert_cmpint(fs_name(f, FUSE_UNLINK, ROOT, n), ==, L_EINVAL);
        g_assert_cmpint(fs_name(f, FUSE_RMDIR, ROOT, n), ==, L_EINVAL);
        g_assert_cmpint(fs_link(f, node, ROOT, n), ==, L_EINVAL);
        g_assert_cmpint(fs_rename(f, ROOT, n, ROOT, "x", 0), ==, L_EINVAL);
        g_assert_cmpint(fs_rename(f, ROOT, "file", ROOT, n, 0), ==, L_EINVAL);
    }
}

/* No symbolic link is followed, neither as the last component nor before it */
static void test_symlinks(Fixture *f, gconstpointer data)
{
    uint64_t link, up, node, fh;

    g_assert_cmpint(fs_symlink(f, ROOT, "link", f->secret, &link), ==, 0);
    g_assert_cmpint(fs_symlink(f, ROOT, "up", "..", &up), ==, 0);

    for (uint32_t flags = 0; flags <= 2; flags++) {
        g_assert_cmpint(fs_open(f, FUSE_OPEN, link, flags, &fh), !=, 0);
        g_assert_cmpint(fs_open(f, FUSE_OPEN, link, flags | L_O_TRUNC, &fh),
                        !=, 0);
        g_assert_cmpint(fs_open(f, FUSE_OPEN, up, flags, &fh), !=, 0);
        g_assert_cmpint(fs_open(f, FUSE_OPENDIR, up, flags, &fh), !=, 0);
        g_assert_cmpint(fs_create(f, ROOT, "link", flags, &node, &fh), !=, 0);
        g_assert_cmpint(fs_create(f, ROOT, "link", flags | L_O_TRUNC, &node,
                                  &fh), !=, 0);
    }
    g_assert_cmpint(fs_create(f, ROOT, "link", 2 | L_O_CREAT_EXCL, &node, &fh),
                    ==, L_EEXIST);

    g_assert_cmpint(fs_lookup(f, up, "secret", NULL), ==, L_ENOTDIR);
    g_assert_cmpint(fs_name(f, FUSE_UNLINK, up, "secret"), ==, L_ENOTDIR);
    g_assert_cmpint(fs_mkdir(f, up, "new", NULL), ==, L_ENOTDIR);
    g_assert_cmpint(fs_rename(f, up, "secret", ROOT, "x", 0), ==, L_ENOTDIR);

    /* These are about the link, or fail */
    g_assert_cmpint(fs_setattr(f, link, FATTR_SIZE, 0, 0, 0, 0), !=, 0);
    fs_setattr(f, link, FATTR_MODE, 0, 04777, 0, 0);
    fs_setattr(f, link, FATTR_UID | FATTR_GID, 0, 0, 0, 0);
    fs_setattr(f, link, FATTR_ATIME | FATTR_MTIME, 0, 0, 0, 0);
    fs_setxattr(f, link, "user.evil", "x");
    g_assert_cmpint(fs_link(f, link, ROOT, "hard"), ==, 0);
    g_assert_cmpint(get32(f, ENTRY_ATTR(mode)) & S_IFMT, ==, S_IFLNK);
    g_assert_cmpint(send_msg(msg(f, FUSE_READLINK, link)), ==, 0);
    g_assert_cmpmem(f->out + 16, f->out_len, f->secret, strlen(f->secret));
}

typedef struct RaceState {
    const char *share;
    bool stop;
} RaceState;

/* Swap a directory and a link that leads out of the shared directory */
static void *race_thread(void *opaque)
{
    RaceState *state = opaque;
    g_autofree char *a = g_build_filename(state->share, "a", NULL);
    g_autofree char *b = g_build_filename(state->share, "b", NULL);

    while (!qatomic_read(&state->stop)) {
#ifdef CONFIG_DARWIN
        renamex_np(a, b, RENAME_SWAP);
#endif
    }
    return NULL;
}

static void test_race(Fixture *f, gconstpointer data)
{
    g_autofree char *hidden = g_build_filename(f->dir, "hidden", NULL);
    g_autofree char *link = g_build_filename(f->share, "b", NULL);
    RaceState state = { .share = f->share };
    QemuThread thread;
    uint64_t dir, node, fh;
    unsigned found = 0;

    /* The directory outside has what the one inside has, and more */
    g_assert_cmpint(g_mkdir(hidden, 0700), ==, 0);
    remove_tree(f->secret);
    f->secret = (g_free(f->secret), g_build_filename(hidden, "file", NULL));
    g_assert_true(g_file_set_contents(f->secret, "secret", -1, NULL));
    g_assert_cmpint(fs_mkdir(f, ROOT, "a", &dir), ==, 0);
    g_assert_cmpint(fs_mknod(f, dir, "file", S_IFREG | 0644, 0, &node), ==, 0);
    g_assert_cmpint(symlink("../hidden", link), ==, 0);

    qemu_thread_create(&thread, "race", race_thread, &state,
                       QEMU_THREAD_JOINABLE);
    for (int i = 0; i < 5000; i++) {
        uint64_t n;

        if (i % 100 == 0) {
            /* Nothing that is open from before */
            virtio_fs_server_reset(f->s);
            g_assert_cmpint(fs_init(f), ==, 0);
        }
        if (fs_lookup(f, ROOT, i & 1 ? "a" : "b", &dir) ||
            fs_lookup(f, dir, "file", &n)) {
            continue;
        }
        g_assert_cmpint(get64(f, ENTRY_ATTR(size)), ==, 0);
        if (!fs_open(f, FUSE_OPEN, n, 0, &fh)) {
            found++;
            g_assert_cmpint(fs_read(f, FUSE_READ, fh, 0, 100), ==, 0);
            g_assert_cmpint(f->out_len, ==, 0);
            fs_release(f, FUSE_RELEASE, fh);
        }
        fs_setattr(f, n, FATTR_MODE, 0, 0644, 0, 0);
        fs_name(f, FUSE_UNLINK, dir, "nothing");
    }
    qatomic_set(&state.stop, true);
    qemu_thread_join(&thread);
    g_assert_cmpint(found, >, 0);
}

static void test_ownership(Fixture *f, gconstpointer data)
{
    g_autofree char *path = g_build_filename(f->share, "file", NULL);
    g_autofree char *sub = g_build_filename(f->share, "dir", "sub", NULL);
    uint64_t node, dir;
    struct stat st;

    g_assert_cmpint(fs_mknod(f, ROOT, "file", S_IFREG | 0640, 0, &node), ==,
                    0);
    g_assert_cmpint(fs_setattr(f, node, FATTR_UID | FATTR_GID, 0, 0, 12, 34),
                    ==, 0);
    g_assert_cmpint(fs_setattr(f, node, FATTR_MODE, 0, 06755, 0, 0), ==, 0);
    g_assert_cmpint(get32(f, ATTR(uid)), ==, 12);
    g_assert_cmpint(get32(f, ATTR(gid)), ==, 34);
    g_assert_cmpint(get32(f, ATTR(mode)), ==, S_IFREG | 06755);
    /* The host must not run anything as another user because of the guest */
    g_assert_cmpint(stat(path, &st), ==, 0);
    g_assert_cmpint(st.st_mode, ==, S_IFREG | 0755);
    g_assert_cmpint(st.st_uid, ==, geteuid());

    g_assert_cmpint(fs_setattr(f, node, FATTR_SIZE | FATTR_KILL_SUIDGID, 1, 0,
                               0, 0), ==, 0);
    g_assert_cmpint(get32(f, ATTR(mode)), ==, S_IFREG | 0755);

    /* No access at all for the guest, but the host keeps its own */
    g_assert_cmpint(fs_setattr(f, node, FATTR_MODE, 0, 0, 0, 0), ==, 0);
    g_assert_cmpint(get32(f, ATTR(mode)), ==, S_IFREG);
    g_assert_cmpint(stat(path, &st), ==, 0);
    g_assert_cmpint(st.st_mode, ==, S_IFREG | 0600);

    /* All of it lasts */
    open_server(f, false);
    g_assert_cmpint(fs_lookup(f, ROOT, "file", &node), ==, 0);
    g_assert_cmpint(get32(f, ENTRY_ATTR(uid)), ==, 12);
    g_assert_cmpint(get32(f, ENTRY_ATTR(gid)), ==, 34);
    g_assert_cmpint(get32(f, ENTRY_ATTR(mode)), ==, S_IFREG);

    /* What the host changes is seen, although this is cached */
    g_assert_cmpint(removexattr(path, "user.virtfs.uid", 0), ==, 0);
    g_assert_cmpint(fs_getattr(f, node), ==, 0);
    g_assert_cmpint(get32(f, ATTR(uid)), ==, geteuid());

    /* Devices are files on the host */
    g_assert_cmpint(fs_mknod(f, ROOT, "dev", S_IFCHR | 0666, 0x00100203, &node),
                    ==, 0);
    g_assert_cmpint(get32(f, ENTRY_ATTR(mode)), ==, S_IFCHR | 0666);
    g_assert_cmpint(get32(f, ENTRY_ATTR(rdev)), ==, 0x00100203);

    /* Group and set-group-ID bit are inherited */
    g_assert_cmpint(fs_mkdir(f, ROOT, "dir", &dir), ==, 0);
    g_assert_cmpint(fs_setattr(f, dir, FATTR_GID, 0, 0, 0, 77), ==, 0);
    g_assert_cmpint(fs_setattr(f, dir, FATTR_MODE, 0, 02755, 0, 0), ==, 0);
    g_assert_cmpint(fs_mkdir(f, dir, "sub", NULL), ==, 0);
    g_assert_cmpint(get32(f, ENTRY_ATTR(gid)), ==, 77);
    g_assert_cmpint(get32(f, ENTRY_ATTR(mode)), ==, S_IFDIR | 02755);
    g_assert_cmpint(stat(sub, &st), ==, 0);
    g_assert_cmpint(st.st_mode, ==, S_IFDIR | 0755);
}

static void test_xattr(Fixture *f, gconstpointer data)
{
    g_autofree char *path = g_build_filename(f->share, "file", NULL);
    static const char list[] = "user.a\0security.b";
    uint64_t node;

    g_assert_cmpint(fs_mknod(f, ROOT, "file", S_IFREG | 0644, 0, &node), ==,
                    0);
    g_assert_cmpint(setxattr(path, "com.apple.quarantine", "0", 1, 0, 0), ==,
                    0);
    g_assert_cmpint(fs_setxattr(f, node, "user.a", "1"), ==, 0);
    g_assert_cmpint(fs_setxattr(f, node, "security.b", "2"), ==, 0);
    g_assert_cmpint(getxattr(path, "security.b", NULL, 0, 0, 0), ==, -1);
    g_assert_cmpint(fs_setxattr(f, node, "user.virtfs.uid", "1"), ==, L_EPERM);
    g_assert_cmpint(fs_setxattr(f, node, "user.virtfs.xattr.user.a", "1"), ==,
                    L_EPERM);
    g_assert_cmpint(fs_setxattr(f, node, "com.apple.quarantine", "1"), ==,
                    L_EOPNOTSUPP);
    g_assert_cmpint(fs_setxattr(f, node, "system.x", "1"), ==, L_EOPNOTSUPP);
    g_assert_cmpint(fs_getxattr(f, FUSE_GETXATTR, node, "com.apple.quarantine",
                                100), ==, L_EOPNOTSUPP);
    g_assert_cmpint(fs_getxattr(f, FUSE_GETXATTR, node, "user.virtfs.uid",
                                100), ==, L_ENODATA);
    g_assert_cmpint(fs_getxattr(f, FUSE_GETXATTR, node, "user.none", 100), ==,
                    L_ENODATA);

    g_assert_cmpint(fs_getxattr(f, FUSE_GETXATTR, node, "security.b", 0), ==,
                    0);
    g_assert_cmpint(get32(f, 0), ==, 1);
    g_assert_cmpint(fs_getxattr(f, FUSE_GETXATTR, node, "security.b", 9), ==,
                    0);
    g_assert_cmpmem(f->out + 16, f->out_len, "2", 1);
    g_assert_cmpint(fs_getxattr(f, FUSE_LISTXATTR, node, NULL, 0), ==, 0);
    g_assert_cmpint(get32(f, 0), ==, sizeof(list));
    g_assert_cmpint(fs_getxattr(f, FUSE_LISTXATTR, node, NULL, 5), ==,
                    L_ERANGE);
    g_assert_cmpint(fs_getxattr(f, FUSE_LISTXATTR, node, NULL, 1000), ==, 0);
    g_assert_cmpint(f->out_len, ==, sizeof(list));
    g_assert_cmpint(fs_name(f, FUSE_REMOVEXATTR, node, "user.a"), ==, 0);
    g_assert_cmpint(fs_name(f, FUSE_REMOVEXATTR, node, "user.a"), ==,
                    L_ENODATA);
}

/* The guest keeps using files while they are renamed, linked and removed */
static void test_moves(Fixture *f, gconstpointer data)
{
    g_autofree char *dir = g_build_filename(f->share, "d2", NULL);
    g_autofree char *moved = g_build_filename(f->share, "moved", NULL);
    g_autofree char *outside = g_build_filename(f->dir, "outside", NULL);
    uint64_t d1, d2, node, n, fh, fh2;

    g_assert_cmpint(fs_mkdir(f, ROOT, "d1", &d1), ==, 0);
    g_assert_cmpint(fs_create(f, d1, "a", 2, &node, &fh), ==, 0);
    g_assert_cmpint(fs_link(f, node, d1, "b"), ==, 0);
    g_assert_cmpint(get64(f, 0), ==, node);
    g_assert_cmpint(get32(f, ENTRY_ATTR(nlink)), ==, 2);
    g_assert_cmpint(fs_name(f, FUSE_UNLINK, d1, "b"), ==, 0);
    g_assert_cmpint(fs_release(f, FUSE_RELEASE, fh), ==, 0);
    g_assert_cmpint(fs_getattr(f, node), ==, 0);
    g_assert_cmpint(get32(f, ATTR(nlink)), ==, 1);

    g_assert_cmpint(fs_rename(f, ROOT, "d1", ROOT, "d2", 0), ==, 0);
    g_assert_cmpint(fs_getattr(f, node), ==, 0);
    g_assert_cmpint(fs_mkdir(f, ROOT, "d1", &d2), ==, 0);
    g_assert_cmpint(fs_mknod(f, d2, "a", S_IFREG, 0, &n), ==, 0);
    g_assert_cmpint(n, !=, node);
    g_assert_cmpint(fs_rename(f, d1, "a", d2, "a", 1), ==, L_EEXIST);
    g_assert_cmpint(fs_rename(f, d1, "a", d2, "a", 3), ==, L_EINVAL);
    g_assert_cmpint(fs_rename(f, d1, "a", d2, "a", 2), ==, 0);
    g_assert_cmpint(fs_lookup(f, d2, "a", &n), ==, 0);
    g_assert_cmpint(n, ==, node);

    /* Open files can still be used when they have no name */
    g_assert_cmpint(fs_open(f, FUSE_OPEN, node, 2, &fh), ==, 0);
    g_assert_cmpint(fs_name(f, FUSE_UNLINK, d2, "a"), ==, 0);
    g_assert_cmpint(fs_write(f, fh, 0, "x", 1, 2), ==, 0);
    g_assert_cmpint(fs_getattr(f, node), ==, 0);
    g_assert_cmpint(get32(f, ATTR(nlink)), ==, 0);
    g_assert_cmpint(fs_setattr(f, node, FATTR_MODE, 0, 0600, 0, 0), ==, 0);
    g_assert_cmpint(fs_open(f, FUSE_OPEN, node, 0, &fh2), ==, 0);
    g_assert_cmpint(fs_release(f, FUSE_RELEASE, fh2), ==, 0);
    g_assert_cmpint(fs_release(f, FUSE_RELEASE, fh), ==, 0);
    g_assert_cmpint(fs_getattr(f, node), ==, L_ESTALE);

    /* It keeps its owner and its mode, which are not those of the host file */
    g_assert_cmpint(fs_create(f, d2, "tmp", 2, &node, &fh), ==, 0);
    g_assert_cmpint(fs_setattr(f, node, FATTR_MODE, 0, 0400, 0, 0), ==, 0);
    g_assert_cmpint(fs_setxattr(f, node, "user.a", "1"), ==, 0);
    g_assert_cmpint(fs_name(f, FUSE_UNLINK, d2, "tmp"), ==, 0);
    g_assert_cmpint(fs_getattr(f, node), ==, 0);
    g_assert_cmpint(get32(f, ATTR(uid)), ==, 1000);
    g_assert_cmpint(get32(f, ATTR(mode)), ==, S_IFREG | 0400);
    g_assert_cmpint(fs_getxattr(f, FUSE_GETXATTR, node, "user.a", 9), ==, 0);
    /* Appending does not overwrite it, although it cannot be opened again */
    g_assert_cmpint(fs_write(f, fh, 0, "one", 3, 2), ==, 0);
    g_assert_cmpint(fs_open(f, FUSE_OPEN, node, 1 | L_O_APPEND, &fh2), ==, 0);
    g_assert_cmpint(fs_write(f, fh2, 3, "two", 3, 1 | L_O_APPEND), ==, 0);
    g_assert_cmpint(fs_read(f, FUSE_READ, fh, 0, 100), ==, 0);
    g_assert_cmpmem(f->out + 16, f->out_len, "onetwo", 6);
    g_assert_cmpint(fs_release(f, FUSE_RELEASE, fh2), ==, 0);
    g_assert_cmpint(fs_release(f, FUSE_RELEASE, fh), ==, 0);

    /* The same directory under a name that differs only in case */
    if (!fs_lookup(f, ROOT, "D2", &n) && n == d1) {
        g_assert_cmpint(fs_rename(f, ROOT, "d2", ROOT, "D2", 0), ==, 0);
        g_assert_cmpint(fs_getattr(f, d1), ==, 0);
        g_assert_cmpint(get32(f, ATTR(nlink)), >, 0);
        g_assert_cmpint(fs_rename(f, ROOT, "D2", ROOT, "d2", 0), ==, 0);
    }

    /* The host may move them as well, but no longer when it is out of here */
    g_assert_cmpint(fs_create(f, d1, "c", 2, &node, &fh), ==, 0);
    g_assert_cmpint(fs_release(f, FUSE_RELEASE, fh), ==, 0);
    dir = (g_free(dir), g_build_filename(f->share, "d2", "c", NULL));
    g_assert_cmpint(rename(dir, moved), ==, 0);
    g_assert_cmpint(fs_getattr(f, node), ==, 0);
    g_assert_cmpint(rename(moved, outside), ==, 0);
    g_assert_cmpint(fs_getattr(f, node), ==, L_ESTALE);
    g_assert_cmpint(fs_open(f, FUSE_OPEN, node, 0, &fh), ==, L_ESTALE);
    g_assert_cmpint(fs_getxattr(f, FUSE_LISTXATTR, node, NULL, 100), ==,
                    L_ESTALE);
}

static void test_append(Fixture *f, gconstpointer data)
{
    g_autofree char *path = g_build_filename(f->share, "log", NULL);
    g_autofree char *contents = NULL;
    uint64_t node, fh;
    FILE *file;

    g_assert_cmpint(fs_create(f, ROOT, "log", 1 | L_O_APPEND, &node, &fh), ==,
                    0);
    g_assert_cmpint(fs_write(f, fh, 0, "guest", 5, 1 | L_O_APPEND), ==, 0);
    file = fopen(path, "a");
    fputs(" host", file);
    fclose(file);
    /* At the offset where the guest believes the end to be */
    g_assert_cmpint(fs_write(f, fh, 5, " guest", 6, 1 | L_O_APPEND), ==, 0);
    g_assert_true(g_file_get_contents(path, &contents, NULL, NULL));
    g_assert_cmpstr(contents, ==, "guest host guest");
    g_assert_cmpint(fs_release(f, FUSE_RELEASE, fh), ==, 0);

    /* Linux also truncates files that are only read */
    g_assert_cmpint(fs_open(f, FUSE_OPEN, node, L_O_TRUNC, &fh), ==, 0);
    g_assert_cmpint(fs_getattr(f, node), ==, 0);
    g_assert_cmpint(get64(f, ATTR(size)), ==, 0);
    g_assert_cmpint(fs_release(f, FUSE_RELEASE, fh), ==, 0);
}

static void test_fallocate(Fixture *f, gconstpointer data)
{
    static const struct {
        uint32_t mode;
        uint64_t offset;
        uint64_t length;
        int err;
        uint64_t size;
    } steps[] = {
        { 0, 0, 100000, 0, 100000 },
        { 0, 10, 10, 0, 100000 },
        { 1, 0, 200000, 0, 100000 },
        { 3, 100, 50000, 0, 100000 },
        { 3, 99999, 1ull << 40, 0, 100000 },
        { 2, 0, 1, L_EOPNOTSUPP, 100000 },
        { 16, 90000, 20000, 0, 110000 },
        { 17, 100000, 20000, 0, 110000 },
        { 8, 0, 4096, L_EOPNOTSUPP, 110000 },
        { 0, 0, 0, L_EINVAL, 110000 },
        { 0, UINT64_MAX, 2, L_EINVAL, 110000 },
        { 0, INT64_MAX, 1, 27, 110000 },
    };
    uint64_t node, fh;

    g_assert_cmpint(fs_create(f, ROOT, "f", 2, &node, &fh), ==, 0);
    for (int i = 0; i < G_N_ELEMENTS(steps); i++) {
        Msg m = msg(f, FUSE_FALLOCATE, node);

        g_assert_cmpint(fs_write(f, fh, 99, "ab", 2, 2), ==, 0);
        put64(&m, fh);
        put64(&m, steps[i].offset);
        put64(&m, steps[i].length);
        put32(&m, steps[i].mode);
        put32(&m, 0);
        g_assert_cmpint(send_msg(m), ==, steps[i].err);
        g_assert_cmpint(fs_getattr(f, node), ==, 0);
        g_assert_cmpint(get64(f, ATTR(size)), ==, steps[i].size);
        g_assert_cmpint(fs_read(f, FUSE_READ, fh, 99, 2), ==, 0);
        g_assert_cmpmem(f->out + 16, 2, i == 3 ? "a\0" : "ab", 2);
    }
}

static void test_readdir(Fixture *f, gconstpointer data)
{
    uint64_t dir, fh, node, off, pos;
    unsigned entries = 0;

    /* Files on the host that are something else for the guest */
    g_assert_cmpint(fs_mkdir(f, ROOT, "fifo", &dir), ==, 0);
    g_assert_cmpint(fs_mknod(f, dir, "fifo", S_IFIFO, 0, NULL), ==, 0);
    g_assert_cmpint(fs_open(f, FUSE_OPENDIR, dir, 0, &fh), ==, 0);
    g_assert_cmpint(fs_read(f, FUSE_READDIR, fh, 2, 4096), ==, 0);
    g_assert_cmpint(get32(f, offsetof(struct fuse_dirent, type)), ==, DT_FIFO);
    g_assert_cmpint(fs_release(f, FUSE_RELEASEDIR, fh), ==, 0);

    g_assert_cmpint(fs_mkdir(f, ROOT, "dir", &dir), ==, 0);
    for (int i = 0; i < 300; i++) {
        g_autofree char *name = g_strdup_printf("file-%d", i);

        g_assert_cmpint(fs_mknod(f, dir, name, S_IFREG, 0, NULL), ==, 0);
    }
    g_assert_cmpint(fs_open(f, FUSE_OPEN, dir, 0, &fh), ==, L_EISDIR);
    g_assert_cmpint(fs_open(f, FUSE_OPENDIR, dir, 0, &fh), ==, 0);
    g_assert_cmpint(fs_read(f, FUSE_READ, fh, 0, 100), ==, L_EBADF);

    for (int plus = 0; plus <= 1; plus++) {
        size_t head = plus ? sizeof(struct fuse_entry_out) : 0;

        entries = 0;
        off = 0;
        for (;;) {
            g_assert_cmpint(fs_read(f, plus ? FUSE_READDIRPLUS : FUSE_READDIR,
                                    fh, off, 4096), ==, 0);
            g_assert_cmpint(f->out_len, <=, 4096);
            if (!f->out_len) {
                break;
            }
            for (pos = 0; pos < f->out_len;) {
                node = plus ? get64(f, pos) : 0;
                pos += head;
                off = get64(f, pos + 8);
                g_assert_cmpint(off, ==, ++entries);
                pos += ROUND_UP(sizeof(struct fuse_dirent) +
                                get32(f, pos + 16), 8);
                g_assert(!node || node > dir);
            }
            g_assert_cmpint(pos, ==, f->out_len);
        }
        g_assert_cmpint(entries, ==, 302);
    }
    g_assert_cmpint(fs_read(f, FUSE_READDIR, fh, UINT64_MAX, 4096), ==, 0);
    g_assert_cmpint(f->out_len, ==, 0);
    g_assert_cmpint(fs_release(f, FUSE_RELEASEDIR, fh), ==, 0);
}

static void test_readonly(Fixture *f, gconstpointer data)
{
    uint64_t node, fh;

    g_assert_cmpint(fs_mknod(f, ROOT, "file", S_IFREG | 0644, 0, NULL), ==, 0);
    open_server(f, true);
    g_assert_cmpint(fs_lookup(f, ROOT, "file", &node), ==, 0);
    g_assert_cmpint(fs_open(f, FUSE_OPEN, node, 1, &fh), ==, L_EROFS);
    g_assert_cmpint(fs_open(f, FUSE_OPEN, node, 2, &fh), ==, L_EROFS);
    g_assert_cmpint(fs_open(f, FUSE_OPEN, node, L_O_TRUNC, &fh), ==, L_EROFS);
    g_assert_cmpint(fs_create(f, ROOT, "file", 0, &node, &fh), ==, L_EROFS);
    g_assert_cmpint(fs_mkdir(f, ROOT, "x", NULL), ==, L_EROFS);
    g_assert_cmpint(fs_mknod(f, ROOT, "x", S_IFREG, 0, NULL), ==, L_EROFS);
    g_assert_cmpint(fs_symlink(f, ROOT, "x", "y", NULL), ==, L_EROFS);
    g_assert_cmpint(fs_link(f, node, ROOT, "x"), ==, L_EROFS);
    g_assert_cmpint(fs_name(f, FUSE_UNLINK, ROOT, "file"), ==, L_EROFS);
    g_assert_cmpint(fs_rename(f, ROOT, "file", ROOT, "x", 0), ==, L_EROFS);
    g_assert_cmpint(fs_setattr(f, node, FATTR_SIZE, 0, 0, 0, 0), ==, L_EROFS);
    g_assert_cmpint(fs_setxattr(f, node, "user.a", "1"), ==, L_EROFS);
    g_assert_cmpint(fs_name(f, FUSE_REMOVEXATTR, node, "user.a"), ==, L_EROFS);
    g_assert_cmpint(fs_open(f, FUSE_OPEN, node, 0, &fh), ==, 0);
    g_assert_cmpint(fs_write(f, fh, 0, "x", 1, 0), ==, L_EBADF);
}

static void test_messages(Fixture *f, gconstpointer data)
{
    uint64_t node, fh;
    Msg m;

    /* Before the session starts */
    virtio_fs_server_reset(f->s);
    f->big_endian = false;
    g_assert_cmpint(fs_lookup(f, ROOT, "x", NULL), ==, L_EIO);
    g_assert_cmpint(fs_init(f), ==, 0);

    /* The reply has no place, or its header has none */
    m = msg(f, FUSE_LOOKUP, ROOT);
    put_str(&m, "x");
    g_assert_cmpint(send_sized(&m, 60), ==, L_ERANGE);
    m = msg(f, FUSE_LOOKUP, ROOT);
    put_str(&m, "x");
    g_assert_cmpint(send_sized(&m, 15), ==, -1);

    /* Strings without an end, and requests that are cut off or too long */
    m = msg(f, FUSE_LOOKUP, ROOT);
    g_byte_array_append(m.buf, (const void *)"x", 1);
    g_assert_cmpint(send_msg(m), ==, L_EINVAL);
    for (uint32_t opcode = 0; opcode < 70; opcode++) {
        m = msg(f, opcode, ROOT);
        put32(&m, 0);
        send_msg(m);
        g_assert_cmpint(fs_init(f), ==, 0);
        m = msg(f, opcode, ROOT);
        g_byte_array_set_size(m.buf, 200000);
        memset(m.buf->data + 40, 0, 200000 - 40);
        send_msg(m);
        g_assert_cmpint(fs_init(f), ==, 0);
    }
    m = msg(f, 0x7fffffff, ROOT);
    g_assert_cmpint(send_msg(m), ==, L_ENOSYS);

    /* More data than there is */
    g_assert_cmpint(fs_create(f, ROOT, "file", 2, &node, &fh), ==, 0);
    g_assert_cmpint(fs_write(f, fh, 0, "x", 100, 2), ==, L_EINVAL);
    g_assert_cmpint(fs_write(f, fh, UINT64_MAX, "x", 1, 2), !=, 0);
    g_assert_cmpint(fs_read(f, FUSE_READ, fh, UINT64_MAX, 1), ==, L_EINVAL);
    g_assert_cmpint(fs_read(f, FUSE_READ, fh, 0, UINT32_MAX), ==, 0);

    /* Lookups are forgotten too often, for the root as well */
    for (int i = 0; i < 2; i++) {
        m = msg(f, FUSE_FORGET, i ? node : ROOT);
        put64(&m, UINT64_MAX);
        g_assert_cmpint(send_msg(m), ==, -1);
    }
    g_assert_cmpint(fs_getattr(f, ROOT), ==, 0);
    g_assert_cmpint(fs_getattr(f, node), ==, 0);        /* it is still open */
    g_assert_cmpint(fs_release(f, FUSE_RELEASE, fh), ==, 0);
    g_assert_cmpint(fs_getattr(f, node), ==, L_ESTALE);
}

/* Random requests, by several threads, with values that are close to right */
#define FUZZ_THREADS 4

static void *fuzz_thread(void *opaque)
{
    Fixture *f = g_memdup2(opaque, sizeof(*f));
    g_autoptr(GRand) rand = g_rand_new_with_seed(g_test_rand_int() ^
                                                 qemu_get_thread_id());
    static const char *const names[] = {
        "a", "b", "A", "dir", "link", "..", "../secret", "/", "x/y", "",
        "user.a", "security.capability", "user.virtfs.uid",
    };

    for (unsigned i = 0; i < f->iterations; i++) {
        uint32_t opcode = g_rand_int_range(rand, 0, FUSE_STATX + 1);
        Msg m;
        int words;

        if ((opcode == FUSE_INIT || opcode == FUSE_DESTROY) &&
            g_rand_int_range(rand, 0, 100)) {
            continue;
        }
        if (opcode == FUSE_SYNCFS || opcode == FUSE_FALLOCATE) {
            continue;           /* slow, and may fill the disk */
        }
        m = msg(f, opcode, g_rand_int_range(rand, 0, 20));
        words = g_rand_int_range(rand, 0, 24);
        for (int j = 0; j < words; j++) {
            put32(&m, g_rand_int_range(rand, 0, 4)
                      ? g_rand_int_range(rand, 0, 20)
                      : g_rand_int(rand) >> g_rand_int_range(rand, 0, 32));
        }
        for (int j = 0; j < 2; j++) {
            put_str(&m, names[g_rand_int_range(rand, 0,
                                               G_N_ELEMENTS(names))]);
        }
        send_sized(&m, g_rand_int_range(rand, 0, 2)
                       ? 8192 : g_rand_int_range(rand, 0, 200));
        if (opcode == FUSE_DESTROY) {
            fs_init(f);
        }
    }
    g_free(f);
    return NULL;
}

static void test_fuzz(Fixture *f, gconstpointer data)
{
    QemuThread threads[FUZZ_THREADS];

    f->iterations = g_test_thorough() ? 1000000 : 20000;
    for (int i = 0; i < FUZZ_THREADS; i++) {
        qemu_thread_create(&threads[i], "fuzz", fuzz_thread, f,
                           QEMU_THREAD_JOINABLE);
    }
    for (int i = 0; i < FUZZ_THREADS; i++) {
        qemu_thread_join(&threads[i]);
    }
}

int main(int argc, char **argv)
{
    static const struct {
        const char *name;
        void (*fn)(Fixture *f, gconstpointer data);
    } tests[] = {
        { "basic", test_basic },
        { "names", test_names },
        { "symlinks", test_symlinks },
        { "race", test_race },
        { "ownership", test_ownership },
        { "xattr", test_xattr },
        { "moves", test_moves },
        { "append", test_append },
        { "fallocate", test_fallocate },
        { "readdir", test_readdir },
        { "readonly", test_readonly },
        { "messages", test_messages },
        { "fuzz", test_fuzz },
    };

    g_test_init(&argc, &argv, NULL);
    for (int i = 0; i < G_N_ELEMENTS(tests); i++) {
        g_autofree char *path = g_strdup_printf("/virtio-fs/%s",
                                                tests[i].name);

        g_test_add(path, Fixture, GINT_TO_POINTER(false), setup, tests[i].fn,
                   teardown);
    }
    g_test_add("/virtio-fs/big-endian", Fixture, GINT_TO_POINTER(true), setup,
               test_basic, teardown);
    return g_test_run();
}
