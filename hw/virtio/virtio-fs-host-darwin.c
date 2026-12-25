/*
 * Host side of the built-in virtio-fs device, for macOS and iOS
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The guest is not trusted: whatever it sends, it must not reach a file
 * outside of the shared directory.  A path is therefore never put together
 * from what the guest sent and then resolved.  Each system call takes the
 * file descriptor of a directory that is known to be in the tree, plus one
 * path component, and does not follow a symbolic link there.
 *
 * Darwin has no O_PATH, and an app may have only a few hundred open files on
 * iOS, so a node does not own a file descriptor.  It remembers the names it
 * was seen by, each as the node of the directory plus the name in it.  When a
 * file is needed, it is opened by one of these names, and used only if it is
 * the file with the node's device and inode number.  Descriptors of
 * directories, which almost every request needs, are kept in a cache.
 *
 * The host user cannot give files away, or create devices.  What the guest
 * asks for and the host file cannot have is kept in extended attributes, the
 * same as those that virtio-9p uses with security_model=mapped-xattr, so a
 * directory can be shared either way.
 */

#include "qemu/osdep.h"
#include <dirent.h>
#include <sys/attr.h>
#include <sys/fsgetpath.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/xattr.h>
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "qemu/lockable.h"
#include "qemu/queue.h"
#include "qemu/thread.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "virtio-fs-host.h"

#define OWN_PREFIX          "user.virtfs."
#define OWN_UID             OWN_PREFIX "uid"
#define OWN_GID             OWN_PREFIX "gid"
#define OWN_MODE            OWN_PREFIX "mode"
#define OWN_RDEV            OWN_PREFIX "rdev"
/* Guest attributes outside of the user namespace, followed by their name */
#define GUEST_XATTR_PREFIX  OWN_PREFIX "xattr."
#define CAPABILITY_XATTR    GUEST_XATTR_PREFIX "security.capability"

/* Largest list of extended attributes that Linux takes */
#define XATTR_LIST_SIZE_MAX 65536

/* Names remembered of a file with several hard links */
#define NODE_NAMES_MAX      64
/* Length of a directory entry's name in Darwin's struct dirent */
#define NAME_SIZE           1024
/* All directories being listed at one time */
#define DIR_LIST_BYTES_MAX  (256 * MiB)

/* How a file is opened that is only looked at, or whose attributes change */
#define O_META              (O_RDONLY | O_SYMLINK | O_NONBLOCK)

typedef struct Node Node;

typedef struct DirFd {
    int fd;
    int refs;                   /* atomic; increased with the lock held only */
} DirFd;

typedef struct NodeName {
    QTAILQ_ENTRY(NodeName) next;
    Node *dir;
    char name[];
} NodeName;

/* What the extended attributes say about a file */
typedef struct Ownership {
    bool has_uid;
    bool has_gid;
    bool has_mode;
    bool has_rdev;
    uint32_t uid;
    uint32_t gid;
    uint32_t mode;
    dev_t rdev;
} Ownership;

typedef struct NodeKey {
    dev_t dev;
    ino_t ino;
} NodeKey;

/* Everything in here is protected by the lock, unless the comment says so */
struct Node {
    uint64_t nodeid;            /* constant */
    NodeKey key;                /* constant */
    mode_t type;                /* constant */
    bool in_keys;               /* found by its key */
    bool removed;               /* a directory that the guest has removed */
    /* One for all lookups of the guest, and one for each other user */
    unsigned refs;
    uint64_t nlookup;
    /* The latest is first.  A directory has at most one. */
    QTAILQ_HEAD(, NodeName) names;
    unsigned n_names;
    QLIST_HEAD(, VirtIOFSHandle) handles;
    /* Directories only */
    DirFd *dirfd;
    QTAILQ_ENTRY(Node) dirfd_lru;
    /* Valid for as long as the file's ctime does not change */
    Ownership own;
    struct timespec own_ctime;
    unsigned own_writes;        /* the ctime may be too coarse to show them */
    bool own_valid;
    /* What the file was like when the guest was last told; atomic */
    bool has_sid;
    bool has_capability;
    /* When the guest opened the file */
    bool opened;
    off_t opened_size;
    struct timespec opened_mtime;
    struct timespec opened_ctime;
};

typedef struct DirList {
    GByteArray *data;
    GArray *index;              /* position of each entry in data */
} DirList;

typedef struct DirListEntry {
    uint64_t ino;
    uint8_t type;
    char name[];
} DirListEntry;

struct VirtIOFSHandle {
    uint64_t fh;
    int refs;                   /* atomic; increased with the lock held only */
    Node *node;
    QLIST_ENTRY(VirtIOFSHandle) next;
    int fd;
    int access;
    bool append;
    bool dir;
    QemuMutex list_lock;
    DirList list;
};

struct VirtIOFSHost {
    bool readonly;
    bool has_uid;
    bool has_gid;
    uint32_t uid;
    uint32_t gid;
    uid_t euid;
    /* Files can be named by their inode number, as in /.vol/device/inode */
    bool volfs;
    fsid_t fsid;
    unsigned max_handles;
    unsigned max_dirfds;

    QemuMutex lock;
    Node *root;
    uint64_t next_nodeid;
    uint64_t next_fh;
    GHashTable *nodes;          /* by nodeid */
    GHashTable *keys;           /* by device and inode number */
    GHashTable *handles;
    QTAILQ_HEAD(, Node) dirfds;
    unsigned n_dirfds;
    size_t dir_list_bytes;
};

/* A name of a node, held independently of the node */
typedef struct NameRef {
    Node *dir;
    char name[NAME_SIZE];
} NameRef;

/* A file descriptor for a node, from wherever it was the cheapest to get */
typedef struct NodeFd {
    int fd;
    DirFd *dirfd;
    VirtIOFSHandle *handle;
} NodeFd;

static bool timespec_equal(const struct timespec *a, const struct timespec *b)
{
    return a->tv_sec == b->tv_sec && a->tv_nsec == b->tv_nsec;
}

static bool name_is_valid(const char *name)
{
    return *name && strlen(name) < NAME_SIZE && !strchr(name, '/') &&
           strcmp(name, ".") && strcmp(name, "..");
}

/* Nodes */

static guint node_key_hash(gconstpointer v)
{
    const NodeKey *key = v;

    return g_int64_hash(&key->ino) ^ key->dev;
}

static gboolean node_key_equal(gconstpointer a, gconstpointer b)
{
    const NodeKey *ka = a, *kb = b;

    return ka->ino == kb->ino && ka->dev == kb->dev;
}

static bool node_is(const Node *node, const struct stat *st)
{
    return st->st_ino == node->key.ino && st->st_dev == node->key.dev &&
           (st->st_mode & S_IFMT) == node->type;
}

static void dirfd_unref(DirFd *dirfd)
{
    if (dirfd && qatomic_fetch_dec(&dirfd->refs) == 1) {
        close(dirfd->fd);
        g_free(dirfd);
    }
}

static void node_drop_dirfd_locked(VirtIOFSHost *fs, Node *node)
{
    if (node->dirfd && node != fs->root) {
        QTAILQ_REMOVE(&fs->dirfds, node, dirfd_lru);
        fs->n_dirfds--;
    }
    dirfd_unref(g_steal_pointer(&node->dirfd));
}

static Node *node_remove_name_locked(Node *node, NodeName *name)
{
    Node *dir = name->dir;

    QTAILQ_REMOVE(&node->names, name, next);
    node->n_names--;
    g_free(name);
    return dir;
}

static void node_unref_locked(VirtIOFSHost *fs, Node *node)
{
    g_autoptr(GPtrArray) dirs = NULL;

    /* A node keeps its directory, which may be the last to do so, and so on */
    for (;;) {
        if (--node->refs == 0) {
            NodeName *name, *next;

            if (node->in_keys) {
                g_hash_table_remove(fs->keys, &node->key);
            }
            g_hash_table_remove(fs->nodes, &node->nodeid);
            node_drop_dirfd_locked(fs, node);
            QTAILQ_FOREACH_SAFE(name, &node->names, next, next) {
                if (!dirs) {
                    dirs = g_ptr_array_new();
                }
                g_ptr_array_add(dirs, node_remove_name_locked(node, name));
            }
            g_free(node);
        }
        if (!dirs || !dirs->len) {
            break;
        }
        node = g_ptr_array_steal_index_fast(dirs, dirs->len - 1);
    }
}

static void node_unref(VirtIOFSHost *fs, Node *node)
{
    if (node) {
        QEMU_LOCK_GUARD(&fs->lock);
        node_unref_locked(fs, node);
    }
}

static Node *node_get(VirtIOFSHost *fs, uint64_t nodeid)
{
    Node *node;

    QEMU_LOCK_GUARD(&fs->lock);
    node = g_hash_table_lookup(fs->nodes, &nodeid);
    if (node) {
        node->refs++;
    }
    return node;
}

static NodeName *node_find_name_locked(Node *node, Node *dir, const char *name)
{
    NodeName *n;

    QTAILQ_FOREACH(n, &node->names, next) {
        if (n->dir == dir && !strcmp(n->name, name)) {
            return n;
        }
    }
    return NULL;
}

static void node_add_name_locked(VirtIOFSHost *fs, Node *node, Node *dir,
                                 const char *name)
{
    unsigned max = node->type == S_IFDIR ? 1 : NODE_NAMES_MAX;
    size_t size = strlen(name) + 1;
    NodeName *n;

    if (node == fs->root) {
        return;
    }
    n = node_find_name_locked(node, dir, name);
    if (n) {
        QTAILQ_REMOVE(&node->names, n, next);
        QTAILQ_INSERT_HEAD(&node->names, n, next);
        return;
    }

    n = g_malloc(sizeof(*n) + size);
    memcpy(n->name, name, size);
    n->dir = dir;
    dir->refs++;
    QTAILQ_INSERT_HEAD(&node->names, n, next);
    if (++node->n_names > max) {
        node_unref_locked(fs, node_remove_name_locked(node,
                                                QTAILQ_LAST(&node->names)));
    }
}

static void node_drop_name_locked(VirtIOFSHost *fs, Node *node, Node *dir,
                                  const char *name)
{
    NodeName *n = node_find_name_locked(node, dir, name);

    if (n) {
        node_unref_locked(fs, node_remove_name_locked(node, n));
    }
}

/* Get the latest name, or return false.  The caller unrefs ref->dir. */
static bool node_name(VirtIOFSHost *fs, Node *node, NameRef *ref)
{
    NodeName *n;

    QEMU_LOCK_GUARD(&fs->lock);
    n = QTAILQ_FIRST(&node->names);
    if (!n) {
        return false;
    }
    n->dir->refs++;
    ref->dir = n->dir;
    pstrcpy(ref->name, sizeof(ref->name), n->name);
    return true;
}

static Node *node_new_locked(VirtIOFSHost *fs, const struct stat *st)
{
    Node *node = g_new0(Node, 1);

    node->nodeid = fs->next_nodeid++;
    node->key.dev = st->st_dev;
    node->key.ino = st->st_ino;
    node->type = st->st_mode & S_IFMT;
    node->refs = 1;
    QTAILQ_INIT(&node->names);
    QLIST_INIT(&node->handles);
    node->in_keys = true;
    g_hash_table_insert(fs->keys, &node->key, node);
    g_hash_table_insert(fs->nodes, &node->nodeid, node);
    return node;
}

/* Count a lookup of the file that @st describes, and return a reference */
static Node *node_enter(VirtIOFSHost *fs, Node *dir, const char *name,
                        const struct stat *st)
{
    NodeKey key = { .dev = st->st_dev, .ino = st->st_ino };
    Node *node;

    QEMU_LOCK_GUARD(&fs->lock);
    node = g_hash_table_lookup(fs->keys, &key);
    if (node && !node_is(node, st)) {
        /* The inode number is in use again, for another file */
        g_hash_table_remove(fs->keys, &key);
        node->in_keys = false;
        node = NULL;
    }
    if (node) {
        node->refs++;
        qatomic_set(&node->removed, false);
    } else {
        node = node_new_locked(fs, st);
    }
    if (node != fs->root && node->nlookup++ == 0) {
        node->refs++;
    }
    node_add_name_locked(fs, node, dir, name);
    return node;
}

static void node_forget_locked(VirtIOFSHost *fs, Node *node, uint64_t count)
{
    if (node == fs->root || !node->nlookup) {
        return;
    }
    node->nlookup -= MIN(node->nlookup, count);
    if (!node->nlookup) {
        node_unref_locked(fs, node);
    }
}

/* Whether a failure to find a file by its name means that it is not there */
static bool name_is_stale(int ret)
{
    return ret == -ENOENT || ret == -ENOTDIR || ret == -ESTALE || ret == -ELOOP;
}

static void node_name_failed(VirtIOFSHost *fs, Node *node, NameRef *ref,
                             int ret)
{
    QEMU_LOCK_GUARD(&fs->lock);
    if (name_is_stale(ret)) {
        node_drop_name_locked(fs, node, ref->dir, ref->name);
    }
    node_unref_locked(fs, ref->dir);
}

/*
 * Find a file that is not where it was, because it was moved on the host, or
 * because it has more hard links than are remembered.  It must still be in
 * the shared directory.
 */
static int node_open_by_id(VirtIOFSHost *fs, Node *node, int flags,
                           struct stat *st)
{
    char root[PATH_MAX], path[PATH_MAX];
    size_t len;
    int fd;

    if (node->key.dev != fs->root->key.dev ||
        (node->type != S_IFDIR && node->type != S_IFREG) ||
        fcntl(fs->root->dirfd->fd, F_GETPATH, root) < 0 ||
        fsgetpath(path, sizeof(path), &fs->fsid, node->key.ino) < 0) {
        return -ESTALE;
    }
    len = strlen(root);
    if (len > 1 && (strncmp(path, root, len) || path[len] != '/')) {
        return -ESTALE;
    }

    fd = open(path, (flags & ~O_SYMLINK) | O_NOFOLLOW_ANY | O_NONBLOCK |
                    O_CLOEXEC);
    if (fd < 0) {
        return errno == EACCES || errno == EPERM ? -errno : -ESTALE;
    }
    if (fstat(fd, st) < 0 || !node_is(node, st)) {
        close(fd);
        return -ESTALE;
    }
    return fd;
}

/* Open the entry of a directory, provided that it is the given node */
static int node_openat(Node *node, int dirfd, const char *name, int flags,
                       struct stat *st)
{
    int fd, ret;

    if (!(flags & O_SYMLINK)) {
        flags |= O_NOFOLLOW;
    }
    fd = openat(dirfd, name, flags | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return -errno;
    }
    if (fstat(fd, st) < 0) {
        ret = -errno;
        close(fd);
        return ret;
    }
    if (!node_is(node, st)) {
        close(fd);
        return -ESTALE;
    }
    return fd;
}

static DirFd *node_cached_dirfd_locked(VirtIOFSHost *fs, Node *dir)
{
    if (dir->dirfd) {
        qatomic_inc(&dir->dirfd->refs);
        if (dir != fs->root) {
            QTAILQ_REMOVE(&fs->dirfds, dir, dirfd_lru);
            QTAILQ_INSERT_HEAD(&fs->dirfds, dir, dirfd_lru);
        }
    }
    return dir->dirfd;
}

static DirFd *node_cache_dirfd(VirtIOFSHost *fs, Node *dir, int fd)
{
    DirFd *dirfd;

    QEMU_LOCK_GUARD(&fs->lock);
    dirfd = node_cached_dirfd_locked(fs, dir);
    if (dirfd) {
        close(fd);
        return dirfd;
    }

    dirfd = g_new(DirFd, 1);
    dirfd->fd = fd;
    dirfd->refs = 2;
    dir->dirfd = dirfd;
    QTAILQ_INSERT_HEAD(&fs->dirfds, dir, dirfd_lru);
    if (++fs->n_dirfds > fs->max_dirfds) {
        node_drop_dirfd_locked(fs, QTAILQ_LAST(&fs->dirfds));
    }
    return dirfd;
}

/* Get a descriptor for a directory, to be used with the *at() functions */
static int node_dirfd(VirtIOFSHost *fs, Node *dir, DirFd **result)
{
    g_autoptr(GPtrArray) chain = NULL;
    DirFd *dirfd;
    Node *node = dir;
    int ret = 0;

    if (dir->type != S_IFDIR) {
        return -ENOTDIR;
    }

    /* Go up to a directory that is open, ... */
    qemu_mutex_lock(&fs->lock);
    while (!(dirfd = node_cached_dirfd_locked(fs, node))) {
        NodeName *name = QTAILQ_FIRST(&node->names);

        if (!chain) {
            chain = g_ptr_array_new();
        }
        node->refs++;
        g_ptr_array_add(chain, node);
        /* Names that are out of date may even form a loop */
        if (!name || chain->len > PATH_MAX) {
            break;
        }
        node = name->dir;
    }
    qemu_mutex_unlock(&fs->lock);

    /* ... and then down again */
    while (chain && chain->len) {
        g_autofree NameRef *ref = g_new(NameRef, 1);
        struct stat st;
        int fd = -ESTALE;

        node = g_ptr_array_steal_index_fast(chain, chain->len - 1);
        if (dirfd && node_name(fs, node, ref)) {
            /* A directory that was moved meanwhile is not found, or found */
            fd = node_openat(node, dirfd->fd, ref->name, O_SEARCH, &st);
            if (fd < 0) {
                node_name_failed(fs, node, ref, fd);
            } else {
                node_unref(fs, ref->dir);
            }
        }
        if (fd < 0 && name_is_stale(fd)) {
            fd = node_open_by_id(fs, node, O_SEARCH, &st);
        }
        dirfd_unref(dirfd);
        dirfd = fd < 0 ? NULL : node_cache_dirfd(fs, node, fd);
        ret = fd < 0 ? fd : 0;
        node_unref(fs, node);
    }

    *result = dirfd;
    return dirfd ? 0 : ret;
}

/* Handles */

static void dir_list_clear(VirtIOFSHost *fs, DirList *list)
{
    if (list->data) {
        QEMU_LOCK_GUARD(&fs->lock);
        fs->dir_list_bytes -= list->data->len;
    }
    g_clear_pointer(&list->data, g_byte_array_unref);
    g_clear_pointer(&list->index, g_array_unref);
}

static void handle_unref(VirtIOFSHost *fs, VirtIOFSHandle *h)
{
    if (h && qatomic_fetch_dec(&h->refs) == 1) {
        close(h->fd);
        dir_list_clear(fs, &h->list);
        qemu_mutex_destroy(&h->list_lock);
        node_unref(fs, h->node);
        g_free(h);
    }
}

static VirtIOFSHandle *handle_get(VirtIOFSHost *fs, uint64_t fh, bool dir)
{
    VirtIOFSHandle *h;

    QEMU_LOCK_GUARD(&fs->lock);
    h = g_hash_table_lookup(fs->handles, &fh);
    if (!h || h->dir != dir) {
        return NULL;
    }
    qatomic_inc(&h->refs);
    return h;
}

/*
 * Any handle of the node that was opened for @access, or for more than that.
 * With O_ACCMODE, it does not matter what for.
 */
static VirtIOFSHandle *node_handle(VirtIOFSHost *fs, Node *node, int access)
{
    VirtIOFSHandle *h;

    QEMU_LOCK_GUARD(&fs->lock);
    QLIST_FOREACH(h, &node->handles, next) {
        if (h->access == O_RDWR || h->access == access ||
            access == O_ACCMODE) {
            qatomic_inc(&h->refs);
            return h;
        }
    }
    return NULL;
}

/* Takes over @fd, also when it fails */
static int handle_new(VirtIOFSHost *fs, Node *node, int fd, int access,
                      bool append, uint64_t *fh)
{
    VirtIOFSHandle *h;

    QEMU_LOCK_GUARD(&fs->lock);
    if (g_hash_table_size(fs->handles) >= fs->max_handles) {
        close(fd);
        return -ENFILE;
    }
    h = g_new0(VirtIOFSHandle, 1);
    h->fh = fs->next_fh++;
    h->refs = 1;
    h->node = node;
    node->refs++;
    h->fd = fd;
    h->access = access;
    h->append = append;
    h->dir = node->type == S_IFDIR;
    qemu_mutex_init(&h->list_lock);
    QLIST_INSERT_HEAD(&node->handles, h, next);
    g_hash_table_insert(fs->handles, &h->fh, h);
    *fh = h->fh;
    return 0;
}

/* Open a node.  Returns a file descriptor that the caller closes. */
static int node_open(VirtIOFSHost *fs, Node *node, int flags, struct stat *st)
{
    NameRef ref;
    DirFd *dirfd;
    int ret;

    switch (node->type) {
    case S_IFDIR:
        ret = node_dirfd(fs, node, &dirfd);
        if (!ret) {
            ret = node_openat(node, dirfd->fd, ".", flags, st);
            dirfd_unref(dirfd);
        }
        return ret;
    case S_IFREG:
    case S_IFLNK:
        break;
    default:
        /* Opening a device or a FIFO has side effects */
        return -EOPNOTSUPP;
    }

    while (node_name(fs, node, &ref)) {
        ret = node_dirfd(fs, ref.dir, &dirfd);
        if (!ret) {
            ret = node_openat(node, dirfd->fd, ref.name, flags, st);
            dirfd_unref(dirfd);
        }
        if (ret >= 0) {
            node_unref(fs, ref.dir);
            return ret;
        }
        node_name_failed(fs, node, &ref, ret);
        if (!name_is_stale(ret)) {
            return ret;
        }
    }
    return node_open_by_id(fs, node, flags, st);
}

static int node_stat(VirtIOFSHost *fs, Node *node, struct stat *st)
{
    VirtIOFSHandle *h;
    NameRef ref;
    DirFd *dirfd;
    int ret;

    if (node->type == S_IFDIR) {
        ret = node_dirfd(fs, node, &dirfd);
        if (!ret) {
            ret = fstat(dirfd->fd, st) < 0 ? -errno : 0;
            dirfd_unref(dirfd);
        }
        return ret;
    }

    while (node_name(fs, node, &ref)) {
        ret = node_dirfd(fs, ref.dir, &dirfd);
        if (!ret) {
            if (fstatat(dirfd->fd, ref.name, st, AT_SYMLINK_NOFOLLOW) < 0) {
                ret = -errno;
            } else if (!node_is(node, st)) {
                ret = -ESTALE;
            }
            dirfd_unref(dirfd);
        }
        if (!ret) {
            node_unref(fs, ref.dir);
            return 0;
        }
        node_name_failed(fs, node, &ref, ret);
        if (!name_is_stale(ret)) {
            return ret;
        }
    }

    /* It may have been removed, and still be open */
    h = node_handle(fs, node, O_ACCMODE);
    if (h) {
        ret = fstat(h->fd, st) < 0 ? -errno : 0;
        handle_unref(fs, h);
        return ret;
    }
    ret = node_open_by_id(fs, node, O_RDONLY, st);
    if (ret >= 0) {
        close(ret);
        ret = 0;
    }
    return ret;
}

static void node_fd_put(VirtIOFSHost *fs, NodeFd *nfd)
{
    if (nfd->dirfd) {
        dirfd_unref(nfd->dirfd);
    } else if (nfd->handle) {
        handle_unref(fs, nfd->handle);
    } else {
        close(nfd->fd);
    }
}

/* Get a file descriptor to read or change a node's attributes with */
static int node_fd(VirtIOFSHost *fs, Node *node, NodeFd *nfd, struct stat *st)
{
    int ret;

    *nfd = (NodeFd) { .fd = -1 };
    if (node->type == S_IFDIR) {
        ret = node_dirfd(fs, node, &nfd->dirfd);
        if (ret) {
            return ret;
        }
        nfd->fd = nfd->dirfd->fd;
    } else {
        nfd->handle = node_handle(fs, node, O_ACCMODE);
        if (!nfd->handle) {
            ret = node_open(fs, node, O_META, st);
            if (ret == -EACCES && node->type == S_IFREG) {
                ret = node_open(fs, node, O_WRONLY, st);
            }
            nfd->fd = ret;
            return MIN(ret, 0);
        }
        nfd->fd = nfd->handle->fd;
    }
    if (fstat(nfd->fd, st) < 0) {
        ret = -errno;
        node_fd_put(fs, nfd);
        return ret;
    }
    return 0;
}

/* Ownership and other attributes */

/*
 * Where to read the extended attributes of a node from: a path that names the
 * file by its inode number, which saves opening it, or a file descriptor.
 */
typedef struct XattrSource {
    char path[64];
    int fd;
} XattrSource;

static ssize_t xattr_list(const XattrSource *src, char *list, size_t size)
{
    ssize_t ret = src->fd >= 0
        ? flistxattr(src->fd, list, size, 0)
        : listxattr(src->path, list, size, XATTR_NOFOLLOW);

    return ret < 0 ? -errno : ret;
}

static ssize_t xattr_get(const XattrSource *src, const char *name,
                         void *value, size_t size)
{
    ssize_t ret = src->fd >= 0
        ? fgetxattr(src->fd, name, value, size, 0, 0)
        : getxattr(src->path, name, value, size, 0, XATTR_NOFOLLOW);

    return ret < 0 ? -errno : ret;
}

static bool xattr_source_by_id(VirtIOFSHost *fs, dev_t dev, ino_t ino,
                               XattrSource *src)
{
    if (!fs->volfs || dev != fs->root->key.dev) {
        return false;
    }
    src->fd = -1;
    snprintf(src->path, sizeof(src->path), "/.vol/%d/%" PRIu64, dev,
             (uint64_t)ino);
    return true;
}

/* All names of extended attributes, each with its terminator */
static ssize_t xattr_list_all(const XattrSource *src, char **list)
{
    size_t size = 1 * KiB;
    ssize_t ret;

    for (;;) {
        *list = g_malloc(size);
        ret = xattr_list(src, *list, size);
        if (ret != -ERANGE || size >= 1 * MiB) {
            return ret;
        }
        g_free(*list);
        size *= 4;
    }
}

static bool xattr_list_has(const char *list, ssize_t len, const char *name)
{
    for (const char *n = list; n < list + len; n += strlen(n) + 1) {
        if (!strcmp(n, name)) {
            return true;
        }
    }
    return false;
}

/* Integers are little endian, and as wide as Darwin's type for them */
static bool xattr_get_int(const XattrSource *src, const char *name,
                          uint32_t *value)
{
    uint8_t buf[8];

    switch (xattr_get(src, name, buf, sizeof(buf))) {
    case 2:
        *value = lduw_le_p(buf);
        return true;
    case 4:
    case 8:
        *value = ldl_le_p(buf);
        return true;
    default:
        return false;
    }
}

static int xattr_set_int(int fd, const char *name, uint32_t value, size_t size)
{
    uint8_t buf[4];

    stl_le_p(buf, value);
    return fsetxattr(fd, name, buf, size, 0, 0) < 0 ? -errno : 0;
}

static int xattr_remove(int fd, const char *name)
{
    return fremovexattr(fd, name, 0) < 0 && errno != ENOATTR ? -errno : 0;
}

static bool ownership_read(const XattrSource *src, Ownership *own,
                           bool *has_capability)
{
    g_autofree char *list = NULL;
    ssize_t len = xattr_list_all(src, &list);
    uint32_t rdev;

    *own = (Ownership) { };
    *has_capability = false;
    for (const char *name = list; name < list + len; name += strlen(name) + 1) {
        if (!strstart(name, OWN_PREFIX, NULL)) {
            continue;
        }
        if (!strcmp(name, OWN_UID)) {
            own->has_uid = xattr_get_int(src, name, &own->uid);
        } else if (!strcmp(name, OWN_GID)) {
            own->has_gid = xattr_get_int(src, name, &own->gid);
        } else if (!strcmp(name, OWN_MODE)) {
            own->has_mode = xattr_get_int(src, name, &own->mode);
        } else if (!strcmp(name, OWN_RDEV)) {
            own->has_rdev = xattr_get_int(src, name, &rdev);
            own->rdev = rdev;
        } else if (!strcmp(name, CAPABILITY_XATTR)) {
            *has_capability = true;
        }
    }
    return len >= 0;
}

/* Get a node's ownership.  @fd is -1 if the file is not open. */
static void node_ownership(VirtIOFSHost *fs, Node *node, int fd,
                           const struct stat *st, Ownership *own)
{
    XattrSource src = { .fd = fd };
    VirtIOFSHandle *h = NULL;
    bool has_capability, valid;
    bool opened = false;
    unsigned writes;

    WITH_QEMU_LOCK_GUARD(&fs->lock) {
        writes = node->own_writes;
        if (node->own_valid &&
            timespec_equal(&node->own_ctime, &st->st_ctimespec)) {
            *own = node->own;
            return;
        }
    }

    *own = (Ownership) { };
    if (fd < 0) {
        /* A file that was removed can be found only by a handle */
        h = node_handle(fs, node, O_ACCMODE);
        if (h) {
            src.fd = h->fd;
        } else if (!xattr_source_by_id(fs, node->key.dev, node->key.ino,
                                       &src)) {
            struct stat unused;

            src.fd = node_open(fs, node, O_META, &unused);
            if (src.fd < 0) {
                return;
            }
            opened = true;
        }
    }
    valid = ownership_read(&src, own, &has_capability);
    handle_unref(fs, h);
    if (opened) {
        close(src.fd);
    }

    /*
     * If they changed since the caller got @st, so did the ctime, and they
     * are read again the next time.
     */
    QEMU_LOCK_GUARD(&fs->lock);
    if (valid && writes == node->own_writes) {
        node->own = *own;
        node->own_ctime = st->st_ctimespec;
        node->own_valid = true;
        node->has_capability = has_capability;
    }
}

static void node_ownership_written(VirtIOFSHost *fs, Node *node)
{
    QEMU_LOCK_GUARD(&fs->lock);
    node->own_writes++;
    node->own_valid = false;
}

static uint32_t host_uid(VirtIOFSHost *fs, const struct stat *st)
{
    return fs->has_uid && st->st_uid == fs->euid ? fs->uid : st->st_uid;
}

static uint32_t host_gid(VirtIOFSHost *fs, const struct stat *st)
{
    return fs->has_gid && st->st_uid == fs->euid ? fs->gid : st->st_gid;
}

/* A regular file may stand for a file of another type */
static bool ownership_has_type(const Ownership *own, mode_t type)
{
    return type == S_IFREG && own->has_mode && (own->mode & S_IFMT) &&
           (own->mode & S_IFMT) != S_IFREG;
}

/* Linux' encoding of device numbers, for as much as Darwin's can express */
static uint32_t rdev_to_linux(dev_t rdev)
{
    uint32_t maj = major(rdev), min = minor(rdev);

    return (min & 0xff) | (maj << 8) | ((min & ~0xffu) << 12);
}

static bool rdev_from_linux(uint32_t rdev, dev_t *result)
{
    uint32_t maj = extract32(rdev, 8, 12);
    uint32_t min = (rdev & 0xff) | ((rdev >> 12) & 0xfff00);

    *result = makedev(maj, min);
    return maj <= 0xff;
}

static void node_attr(VirtIOFSHost *fs, Node *node, int fd,
                      const struct stat *st, VirtIOFSAttr *attr)
{
    Ownership own = { };

    if (node->type == S_IFDIR || node->type == S_IFREG ||
        node->type == S_IFLNK) {
        node_ownership(fs, node, fd, st, &own);
    }

    *attr = (VirtIOFSAttr) {
        .ino = st->st_ino,
        .size = st->st_size,
        .blocks = st->st_blocks,
        .atime = st->st_atimespec,
        .mtime = st->st_mtimespec,
        .ctime = st->st_ctimespec,
        .mode = st->st_mode,
        /* Darwin does not count down for directories */
        .nlink = qatomic_read(&node->removed) ? 0 : st->st_nlink,
        .uid = own.has_uid ? own.uid : host_uid(fs, st),
        .gid = own.has_gid ? own.gid : host_gid(fs, st),
        .blksize = st->st_blksize,
    };
    if (own.has_mode) {
        attr->mode = node->type | (own.mode & 07777);
        if (ownership_has_type(&own, node->type)) {
            attr->mode = own.mode & (S_IFMT | 07777);
        }
    }
    if (S_ISLNK(attr->mode)) {
        attr->mode |= 0777;
    } else if (S_ISCHR(attr->mode) || S_ISBLK(attr->mode)) {
        attr->rdev = rdev_to_linux(own.has_rdev ? own.rdev : st->st_rdev);
    }

    qatomic_set(&node->has_sid, attr->mode & (S_ISUID | S_ISGID));
}

/* Set or remove one of the attributes, depending on what the file has */
static int ownership_write(int fd, const char *name, uint32_t value,
                           size_t size, uint32_t host_value, bool has_value)
{
    if (value != host_value) {
        return xattr_set_int(fd, name, value, size);
    }
    return has_value ? xattr_remove(fd, name) : 0;
}

/* The functions below change what @st describes, and update it */

static int node_set_owner(VirtIOFSHost *fs, Node *node, int fd,
                          struct stat *st, const uint32_t *uid,
                          const uint32_t *gid)
{
    Ownership own;
    int ret = 0;

    node_ownership(fs, node, fd, st, &own);
    if (uid) {
        ret = ownership_write(fd, OWN_UID, *uid, sizeof(uid_t),
                              host_uid(fs, st), own.has_uid);
    }
    if (gid && !ret) {
        ret = ownership_write(fd, OWN_GID, *gid, sizeof(gid_t),
                              host_gid(fs, st), own.has_gid);
    }
    node_ownership_written(fs, node);
    if (fstat(fd, st) < 0 && !ret) {
        ret = -errno;
    }
    return ret;
}

/*
 * The host file gets the permissions too, so that a program built in the guest
 * can run on the host, but always lets its owner, and with it QEMU, access it.
 * The other bits have a meaning only in the guest.
 */
static mode_t host_mode(mode_t type, uint32_t mode)
{
    return (mode & 0777) | (type == S_IFDIR ? 0700 : 0600);
}

static int node_set_mode(VirtIOFSHost *fs, Node *node, int fd,
                         struct stat *st, uint32_t mode)
{
    mode_t type = node->type, perm = host_mode(node->type, mode);
    Ownership own;
    int ret;

    if (type == S_IFLNK) {
        return -EOPNOTSUPP;
    }

    node_ownership(fs, node, fd, st, &own);
    if ((st->st_mode & 07777) != perm) {
        if (fchmod(fd, perm) == 0) {
            st->st_mode = type | perm;
        } else if (errno != EPERM) {
            return -errno;
        }
        /* The attribute can be set for files of other users, too */
    }

    mode &= 07777;
    if (ownership_has_type(&own, type)) {
        type = own.mode & S_IFMT;
    }
    ret = ownership_write(fd, OWN_MODE, type | mode, sizeof(mode_t),
                          st->st_mode, own.has_mode);
    node_ownership_written(fs, node);
    if (fstat(fd, st) < 0 && !ret) {
        ret = -errno;
    }
    return ret;
}

/*
 * A file whose content changes loses its capabilities.  With @sid, so it does
 * the bits that let it run as another user or group.
 */
static int node_kill_privileges(VirtIOFSHost *fs, Node *node, int fd, bool sid)
{
    VirtIOFSAttr attr;
    uint32_t mode;
    struct stat st;
    int ret;

    if (qatomic_read(&node->has_capability)) {
        ret = xattr_remove(fd, CAPABILITY_XATTR);
        if (ret) {
            return ret;
        }
        qatomic_set(&node->has_capability, false);
    }
    if (!sid || !qatomic_read(&node->has_sid)) {
        return 0;
    }

    if (fstat(fd, &st) < 0) {
        return -errno;
    }
    node_attr(fs, node, fd, &st, &attr);
    mode = attr.mode & ~S_ISUID;
    if (mode & S_IXGRP) {
        mode &= ~S_ISGID;
    }
    if (S_ISDIR(attr.mode) || mode == attr.mode) {
        return 0;
    }
    ret = node_set_mode(fs, node, fd, &st, mode);
    if (!ret) {
        node_attr(fs, node, fd, &st, &attr);
    }
    return ret;
}

/* Finish a lookup.  Takes the reference to the node over. */
static void node_entry(VirtIOFSHost *fs, Node *dir, Node *node, int fd,
                       const struct stat *st, VirtIOFSEntry *e)
{
    e->nodeid = node->nodeid;
    e->submount = node->type == S_IFDIR && node->key.dev != dir->key.dev;
    node_attr(fs, node, fd, st, &e->attr);
    node_unref(fs, node);
}

/* The shared directory */

VirtIOFSHost *virtio_fs_host_new(const VirtIOFSHostConfig *cfg, Error **errp)
{
    VirtIOFSHost *fs;
    struct rlimit nofile;
    struct statfs sfs;
    struct stat st, by_id;
    char path[64];
    unsigned max_files = 256;
    int fd;

    fd = open(cfg->path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0 || fstat(fd, &st) < 0 || fstatfs(fd, &sfs) < 0) {
        error_setg_file_open(errp, errno, cfg->path);
        if (fd >= 0) {
            close(fd);
        }
        return NULL;
    }

    fs = g_new0(VirtIOFSHost, 1);
    fs->readonly = cfg->readonly;
    fs->has_uid = cfg->has_uid;
    fs->has_gid = cfg->has_gid;
    fs->uid = cfg->uid;
    fs->gid = cfg->gid;
    fs->euid = geteuid();
    fs->fsid = sfs.f_fsid;

    /* Leave some to the rest of QEMU */
    if (getrlimit(RLIMIT_NOFILE, &nofile) == 0) {
        max_files = MIN(nofile.rlim_cur, OPEN_MAX);
    }
    fs->max_handles = max_files / 2;
    fs->max_dirfds = MIN(max_files / 8, 512);

    snprintf(path, sizeof(path), "/.vol/%d/%" PRIu64, st.st_dev,
             (uint64_t)st.st_ino);
    fs->volfs = lstat(path, &by_id) == 0 && by_id.st_dev == st.st_dev &&
                by_id.st_ino == st.st_ino;

    qemu_mutex_init(&fs->lock);
    QTAILQ_INIT(&fs->dirfds);
    fs->nodes = g_hash_table_new(g_int64_hash, g_int64_equal);
    fs->keys = g_hash_table_new(node_key_hash, node_key_equal);
    fs->handles = g_hash_table_new(g_int64_hash, g_int64_equal);
    fs->next_nodeid = VIRTIO_FS_ROOT_ID;
    fs->next_fh = 1;

    WITH_QEMU_LOCK_GUARD(&fs->lock) {
        fs->root = node_new_locked(fs, &st);
    }
    fs->root->dirfd = g_new(DirFd, 1);
    fs->root->dirfd->fd = fd;
    fs->root->dirfd->refs = 1;
    return fs;
}

void virtio_fs_host_clear(VirtIOFSHost *fs)
{
    g_autoptr(GPtrArray) handles = g_ptr_array_new();
    g_autoptr(GPtrArray) nodes = g_ptr_array_new();
    GHashTableIter iter;
    gpointer value;

    qemu_mutex_lock(&fs->lock);
    g_hash_table_iter_init(&iter, fs->handles);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        VirtIOFSHandle *h = value;

        QLIST_REMOVE(h, next);
        g_hash_table_iter_remove(&iter);
        g_ptr_array_add(handles, h);
    }

    g_hash_table_iter_init(&iter, fs->nodes);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        Node *node = value;

        node->refs++;
        g_ptr_array_add(nodes, node);
    }
    for (guint i = 0; i < nodes->len; i++) {
        Node *node = g_ptr_array_index(nodes, i);
        NodeName *name, *next;

        QTAILQ_FOREACH_SAFE(name, &node->names, next, next) {
            node_unref_locked(fs, node_remove_name_locked(node, name));
        }
        node_forget_locked(fs, node, UINT64_MAX);
        node_unref_locked(fs, node);
    }
    fs->root->opened = false;
    qemu_mutex_unlock(&fs->lock);

    for (guint i = 0; i < handles->len; i++) {
        handle_unref(fs, g_ptr_array_index(handles, i));
    }
}

void virtio_fs_host_free(VirtIOFSHost *fs)
{
    if (!fs) {
        return;
    }
    virtio_fs_host_clear(fs);
    node_unref(fs, fs->root);
    g_hash_table_unref(fs->handles);
    g_hash_table_unref(fs->keys);
    g_hash_table_unref(fs->nodes);
    qemu_mutex_destroy(&fs->lock);
    g_free(fs);
}

int virtio_fs_host_statfs(VirtIOFSHost *fs, uint64_t nodeid,
                          VirtIOFSStatfs *result)
{
    Node *node = node_get(fs, nodeid);
    NameRef ref;
    struct statfs st;
    DirFd *dirfd;
    int ret;

    if (!node) {
        return -ESTALE;
    }
    if (node->type != S_IFDIR && node_name(fs, node, &ref)) {
        node_unref(fs, node);
        node = ref.dir;
    }
    if (node->type == S_IFDIR) {
        ret = node_dirfd(fs, node, &dirfd);
        if (!ret) {
            ret = fstatfs(dirfd->fd, &st) < 0 ? -errno : 0;
            dirfd_unref(dirfd);
        }
    } else {
        ret = fstatfs(fs->root->dirfd->fd, &st) < 0 ? -errno : 0;
    }
    node_unref(fs, node);
    if (!ret) {
        *result = (VirtIOFSStatfs) {
            .blocks = st.f_blocks,
            .bfree = st.f_bfree,
            .bavail = st.f_bavail,
            .files = st.f_files,
            .ffree = st.f_ffree,
            .bsize = st.f_bsize,
        };
    }
    return ret;
}

int virtio_fs_host_syncfs(VirtIOFSHost *fs, uint64_t nodeid)
{
    Node *node = node_get(fs, nodeid);
    DirFd *dirfd;
    int ret;

    if (!node) {
        return -ESTALE;
    }
    ret = node_dirfd(fs, node, &dirfd);
    if (!ret) {
        ret = fsync_volume_np(dirfd->fd, SYNC_VOLUME_WAIT) < 0 ? -errno : 0;
        dirfd_unref(dirfd);
    }
    node_unref(fs, node);
    return ret;
}

/* Directory entries */

/* Start a request about a name in a directory */
static int entry_begin(VirtIOFSHost *fs, uint64_t parent, const char *name,
                       bool change, Node **dir, DirFd **dirfd)
{
    int ret;

    if (!name_is_valid(name)) {
        return -EINVAL;
    }
    if (change && fs->readonly) {
        return -EROFS;
    }
    *dir = node_get(fs, parent);
    if (!*dir) {
        return -ESTALE;
    }
    ret = node_dirfd(fs, *dir, dirfd);
    if (ret) {
        node_unref(fs, *dir);
    }
    return ret;
}

static void entry_end(VirtIOFSHost *fs, Node *dir, DirFd *dirfd)
{
    dirfd_unref(dirfd);
    node_unref(fs, dir);
}

static int entry_lookup(VirtIOFSHost *fs, Node *dir, int dirfd,
                        const char *name, VirtIOFSEntry *e)
{
    struct stat st;

    if (fstatat(dirfd, name, &st, AT_SYMLINK_NOFOLLOW) < 0) {
        return -errno;
    }
    node_entry(fs, dir, node_enter(fs, dir, name, &st), -1, &st, e);
    return 0;
}

int virtio_fs_host_lookup(VirtIOFSHost *fs, uint64_t parent, const char *name,
                          VirtIOFSEntry *e)
{
    DirFd *dirfd;
    Node *dir;
    int ret = entry_begin(fs, parent, name, false, &dir, &dirfd);

    if (!ret) {
        ret = entry_lookup(fs, dir, dirfd->fd, name, e);
        entry_end(fs, dir, dirfd);
    }
    return ret;
}

void virtio_fs_host_forget(VirtIOFSHost *fs, uint64_t nodeid, uint64_t count)
{
    Node *node;

    QEMU_LOCK_GUARD(&fs->lock);
    node = g_hash_table_lookup(fs->nodes, &nodeid);
    if (node) {
        node_forget_locked(fs, node, count);
    }
}

/*
 * Give a file that was just created the owner and the mode that the guest
 * asked for, and enter it.  On success, @e is filled in, and there is a
 * reference to the node returned.
 */
static int entry_created(VirtIOFSHost *fs, Node *dir, const char *name, int fd,
                         const VirtIOFSCreds *creds, const dev_t *rdev,
                         Node **result, VirtIOFSEntry *e)
{
    uint32_t gid = creds->gid, mode = creds->mode & 07777;
    mode_t type = creds->mode & S_IFMT, host_type, perm;
    Ownership own = { };
    struct stat st;
    Node *node;
    int ret = 0;

    if (qatomic_read(&dir->has_sid)) {
        VirtIOFSAttr attr;

        ret = node_stat(fs, dir, &st);
        if (ret) {
            return ret;
        }
        node_attr(fs, dir, -1, &st, &attr);
        if (attr.mode & S_ISGID) {
            gid = attr.gid;
            if (type == S_IFDIR) {
                mode |= S_ISGID;
            }
        }
    }

    if (fstat(fd, &st) < 0) {
        return -errno;
    }
    host_type = st.st_mode & S_IFMT;
    perm = host_mode(host_type, mode);
    if (host_type != S_IFLNK) {
        if ((st.st_mode & 07777) != perm && fchmod(fd, perm) < 0) {
            return -errno;
        }
        if (type != host_type || mode != perm) {
            own.has_mode = true;
            own.mode = type | mode;
            ret = xattr_set_int(fd, OWN_MODE, own.mode, sizeof(mode_t));
        }
    }
    if (!ret && creds->uid != host_uid(fs, &st)) {
        own.has_uid = true;
        own.uid = creds->uid;
        ret = xattr_set_int(fd, OWN_UID, own.uid, sizeof(uid_t));
    }
    if (!ret && gid != host_gid(fs, &st)) {
        own.has_gid = true;
        own.gid = gid;
        ret = xattr_set_int(fd, OWN_GID, own.gid, sizeof(gid_t));
    }
    if (!ret && rdev) {
        own.has_rdev = true;
        own.rdev = *rdev;
        ret = xattr_set_int(fd, OWN_RDEV, own.rdev, sizeof(dev_t));
    }
    if (!ret && fstat(fd, &st) < 0) {
        ret = -errno;
    }
    if (ret) {
        return ret;
    }

    node = node_enter(fs, dir, name, &st);
    WITH_QEMU_LOCK_GUARD(&fs->lock) {
        node->own = own;
        node->own_ctime = st.st_ctimespec;
        node->own_valid = true;
        node->refs++;
    }
    node_entry(fs, dir, node, fd, &st, e);
    *result = node;
    return 0;
}

int virtio_fs_host_symlink(VirtIOFSHost *fs, uint64_t parent, const char *name,
                           const char *target, const VirtIOFSCreds *creds,
                           VirtIOFSEntry *e)
{
    DirFd *dirfd;
    Node *dir, *node;
    int fd, ret = entry_begin(fs, parent, name, true, &dir, &dirfd);

    if (ret) {
        return ret;
    }
    if (symlinkat(target, dirfd->fd, name) < 0) {
        ret = -errno;
        goto out;
    }
    fd = openat(dirfd->fd, name, O_META | O_CLOEXEC);
    ret = fd < 0 ? -errno
                 : entry_created(fs, dir, name, fd, creds, NULL, &node, e);
    if (fd >= 0) {
        close(fd);
    }
    if (ret) {
        unlinkat(dirfd->fd, name, 0);
    } else {
        node_unref(fs, node);
    }
out:
    entry_end(fs, dir, dirfd);
    return ret;
}

int virtio_fs_host_mkdir(VirtIOFSHost *fs, uint64_t parent, const char *name,
                         const VirtIOFSCreds *creds, VirtIOFSEntry *e)
{
    VirtIOFSCreds dir_creds = *creds;
    DirFd *dirfd;
    Node *dir, *node;
    int fd, ret = entry_begin(fs, parent, name, true, &dir, &dirfd);

    if (ret) {
        return ret;
    }
    if (mkdirat(dirfd->fd, name, host_mode(S_IFDIR, creds->mode)) < 0) {
        ret = -errno;
        goto out;
    }
    dir_creds.mode = S_IFDIR | (creds->mode & 07777);
    fd = openat(dirfd->fd, name,
                O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    ret = fd < 0 ? -errno : entry_created(fs, dir, name, fd, &dir_creds, NULL,
                                          &node, e);
    if (fd >= 0) {
        close(fd);
    }
    if (ret) {
        unlinkat(dirfd->fd, name, AT_REMOVEDIR);
    } else {
        node_unref(fs, node);
    }
out:
    entry_end(fs, dir, dirfd);
    return ret;
}

/* Create a file and return its descriptor */
static int entry_create(VirtIOFSHost *fs, Node *dir, int dirfd,
                        const char *name, int flags,
                        const VirtIOFSCreds *creds, const dev_t *rdev,
                        Node **node, VirtIOFSEntry *e)
{
    int ret, fd = openat(dirfd, name,
                         flags | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                         host_mode(S_IFREG, creds->mode));

    if (fd < 0) {
        return -errno;
    }
    ret = entry_created(fs, dir, name, fd, creds, rdev, node, e);
    if (ret) {
        close(fd);
        unlinkat(dirfd, name, 0);
        return ret;
    }
    return fd;
}

int virtio_fs_host_mknod(VirtIOFSHost *fs, uint64_t parent, const char *name,
                         uint32_t rdev, const VirtIOFSCreds *creds,
                         VirtIOFSEntry *e)
{
    VirtIOFSCreds node_creds = *creds;
    dev_t dev = 0;
    DirFd *dirfd;
    Node *dir, *node;
    int ret;

    switch (creds->mode & S_IFMT) {
    case 0:
        node_creds.mode |= S_IFREG;
        break;
    case S_IFREG:
    case S_IFIFO:
    case S_IFSOCK:
        break;
    case S_IFCHR:
    case S_IFBLK:
        if (!rdev_from_linux(rdev, &dev)) {
            return -EINVAL;
        }
        break;
    default:
        return -EINVAL;
    }

    ret = entry_begin(fs, parent, name, true, &dir, &dirfd);
    if (!ret) {
        ret = entry_create(fs, dir, dirfd->fd, name, O_WRONLY, &node_creds,
                           dev ? &dev : NULL, &node, e);
        if (ret >= 0) {
            close(ret);
            node_unref(fs, node);
            ret = 0;
        }
        entry_end(fs, dir, dirfd);
    }
    return ret;
}

/* Update the names of the file that @st describes, if it is known */
static void entry_moved(VirtIOFSHost *fs, const struct stat *st,
                        Node *olddir, const char *oldname,
                        Node *newdir, const char *newname)
{
    NodeKey key = { .dev = st->st_dev, .ino = st->st_ino };
    Node *node;

    QEMU_LOCK_GUARD(&fs->lock);
    node = g_hash_table_lookup(fs->keys, &key);
    if (node && node_is(node, st)) {
        node->refs++;
        node_drop_name_locked(fs, node, olddir, oldname);
        if (newdir) {
            node_add_name_locked(fs, node, newdir, newname);
        } else if (node->type == S_IFDIR) {
            qatomic_set(&node->removed, true);
        }
        node_unref_locked(fs, node);
    }
}

int virtio_fs_host_unlink(VirtIOFSHost *fs, uint64_t parent, const char *name,
                          bool is_dir)
{
    struct stat st;
    DirFd *dirfd;
    Node *dir;
    int ret = entry_begin(fs, parent, name, true, &dir, &dirfd);

    if (ret) {
        return ret;
    }
    if (fstatat(dirfd->fd, name, &st, AT_SYMLINK_NOFOLLOW) < 0) {
        ret = -errno;
    } else if (S_ISDIR(st.st_mode) != is_dir) {
        ret = is_dir ? -ENOTDIR : -EISDIR;
    } else if (unlinkat(dirfd->fd, name, is_dir ? AT_REMOVEDIR : 0) < 0) {
        ret = -errno;
    } else {
        entry_moved(fs, &st, dir, name, NULL, NULL);
    }
    entry_end(fs, dir, dirfd);
    return ret;
}

int virtio_fs_host_rename(VirtIOFSHost *fs, uint64_t parent, const char *name,
                          uint64_t newparent, const char *newname,
                          unsigned flags)
{
    struct stat old_st, new_st;
    DirFd *old_dirfd, *new_dirfd;
    Node *old_dir, *new_dir;
    bool replaces;
    int ret, host_flags = 0;

    if (flags == VIRTIO_FS_RENAME_NOREPLACE) {
        host_flags = RENAME_EXCL;
    } else if (flags == VIRTIO_FS_RENAME_EXCHANGE) {
        host_flags = RENAME_SWAP;
    } else if (flags) {
        return -EINVAL;
    }

    ret = entry_begin(fs, parent, name, true, &old_dir, &old_dirfd);
    if (ret) {
        return ret;
    }
    ret = entry_begin(fs, newparent, newname, true, &new_dir, &new_dirfd);
    if (ret) {
        goto out_old;
    }

    if (fstatat(old_dirfd->fd, name, &old_st, AT_SYMLINK_NOFOLLOW) < 0) {
        ret = -errno;
        goto out;
    }
    /* It may be the same file, if only the case of the name changes */
    replaces = fstatat(new_dirfd->fd, newname, &new_st,
                       AT_SYMLINK_NOFOLLOW) == 0 &&
               (new_st.st_ino != old_st.st_ino ||
                new_st.st_dev != old_st.st_dev);
    ret = host_flags
        ? renameatx_np(old_dirfd->fd, name, new_dirfd->fd, newname, host_flags)
        : renameat(old_dirfd->fd, name, new_dirfd->fd, newname);
    if (ret < 0) {
        /* Linux' answer from file systems that do not have the flags */
        ret = host_flags && errno == ENOTSUP ? -EINVAL : -errno;
        goto out;
    }

    if (replaces && host_flags == RENAME_SWAP) {
        entry_moved(fs, &new_st, new_dir, newname, old_dir, name);
    } else if (replaces) {
        entry_moved(fs, &new_st, new_dir, newname, NULL, NULL);
    }
    entry_moved(fs, &old_st, old_dir, name, new_dir, newname);

out:
    entry_end(fs, new_dir, new_dirfd);
out_old:
    entry_end(fs, old_dir, old_dirfd);
    return ret;
}

int virtio_fs_host_link(VirtIOFSHost *fs, uint64_t nodeid,
                        uint64_t newparent, const char *newname,
                        VirtIOFSEntry *e)
{
    DirFd *dirfd, *new_dirfd;
    Node *node, *new_dir;
    NameRef ref;
    struct stat st;
    int ret = entry_begin(fs, newparent, newname, true, &new_dir, &new_dirfd);

    if (ret) {
        return ret;
    }
    node = node_get(fs, nodeid);
    if (!node || node->type == S_IFDIR) {
        ret = node ? -EPERM : -ESTALE;
        goto out;
    }

    /* All names that are out of date are forgotten by this */
    ret = node_stat(fs, node, &st);
    if (ret) {
        goto out;
    }
    if (!node_name(fs, node, &ref)) {
        ret = -ENOENT;
        goto out;
    }
    ret = node_dirfd(fs, ref.dir, &dirfd);
    if (!ret) {
        if (linkat(dirfd->fd, ref.name, new_dirfd->fd, newname, 0) < 0) {
            ret = -errno;
        }
        dirfd_unref(dirfd);
    }
    node_unref(fs, ref.dir);
    if (ret) {
        goto out;
    }

    if (fstatat(new_dirfd->fd, newname, &st, AT_SYMLINK_NOFOLLOW) < 0) {
        ret = -errno;
    } else if (!node_is(node, &st)) {
        /* Another file had taken the name of this one */
        unlinkat(new_dirfd->fd, newname, 0);
        ret = -ESTALE;
    } else {
        node_entry(fs, new_dir, node_enter(fs, new_dir, newname, &st), -1, &st,
                   e);
    }
out:
    node_unref(fs, node);
    entry_end(fs, new_dir, new_dirfd);
    return ret;
}

/* Attributes */

int virtio_fs_host_getattr(VirtIOFSHost *fs, uint64_t nodeid,
                           VirtIOFSAttr *attr)
{
    Node *node = node_get(fs, nodeid);
    struct stat st;
    int ret;

    if (!node) {
        return -ESTALE;
    }
    ret = node_stat(fs, node, &st);
    if (!ret) {
        node_attr(fs, node, -1, &st, attr);
    }
    node_unref(fs, node);
    return ret;
}

/* @fd is -1 if the file is not open for writing */
static int node_set_size(VirtIOFSHost *fs, Node *node, int fd, uint64_t size,
                         bool kill_suidgid)
{
    VirtIOFSHandle *h = NULL;
    bool opened = false;
    struct stat st;
    int ret;

    if (node->type != S_IFREG) {
        return -EINVAL;
    }
    if (size > INT64_MAX) {
        return -EFBIG;
    }
    if (fd < 0) {
        h = node_handle(fs, node, O_WRONLY);
        fd = h ? h->fd : node_open(fs, node, O_WRONLY, &st);
        if (fd < 0) {
            return fd;
        }
        opened = !h;
    }
    ret = ftruncate(fd, size) < 0 ? -errno : 0;
    if (!ret) {
        ret = node_kill_privileges(fs, node, fd, kill_suidgid);
    }
    handle_unref(fs, h);
    if (opened) {
        close(fd);
    }
    return ret;
}

int virtio_fs_host_setattr(VirtIOFSHost *fs, uint64_t nodeid,
                           const VirtIOFSSetattr *set, VirtIOFSAttr *attr)
{
    struct stat st;
    NodeFd nfd;
    Node *node;
    int ret;

    if (fs->readonly) {
        return -EROFS;
    }
    node = node_get(fs, nodeid);
    if (!node) {
        return -ESTALE;
    }

    if (set->valid & VIRTIO_FS_SET_SIZE) {
        ret = node_set_size(fs, node, -1, set->size,
                            set->valid & VIRTIO_FS_KILL_SUIDGID);
        if (ret) {
            goto out;
        }
    }

    ret = node_fd(fs, node, &nfd, &st);
    if (ret) {
        goto out;
    }
    if (set->valid & (VIRTIO_FS_SET_UID | VIRTIO_FS_SET_GID)) {
        ret = node_kill_privileges(fs, node, nfd.fd, true);
        if (!ret && fstat(nfd.fd, &st) < 0) {
            ret = -errno;
        }
        if (!ret) {
            ret = node_set_owner(fs, node, nfd.fd, &st,
                                 set->valid & VIRTIO_FS_SET_UID ? &set->uid
                                                                : NULL,
                                 set->valid & VIRTIO_FS_SET_GID ? &set->gid
                                                                : NULL);
        }
    }
    if (!ret && (set->valid & VIRTIO_FS_SET_MODE)) {
        ret = node_set_mode(fs, node, nfd.fd, &st, set->mode);
    }
    if (!ret && (set->valid & (VIRTIO_FS_SET_ATIME | VIRTIO_FS_SET_MTIME))) {
        struct timespec times[2] = {
            { .tv_nsec = UTIME_OMIT }, { .tv_nsec = UTIME_OMIT },
        };

        if (set->valid & VIRTIO_FS_SET_ATIME) {
            times[0] = set->atime;
        }
        if (set->valid & VIRTIO_FS_SET_MTIME) {
            times[1] = set->mtime;
        }
        if (futimens(nfd.fd, times) < 0 || fstat(nfd.fd, &st) < 0) {
            ret = -errno;
        }
    }
    if (!ret) {
        node_attr(fs, node, nfd.fd, &st, attr);
    }
    node_fd_put(fs, &nfd);
out:
    node_unref(fs, node);
    return ret;
}

ssize_t virtio_fs_host_readlink(VirtIOFSHost *fs, uint64_t nodeid,
                                char *buf, size_t size)
{
    Node *node = node_get(fs, nodeid);
    VirtIOFSAttr attr;
    struct stat st;
    NameRef ref;
    DirFd *dirfd;
    ssize_t ret;
    int fd;

    if (!node) {
        return -ESTALE;
    }
    if (node->type == S_IFLNK) {
        /* This makes sure that the latest name is the right one */
        ret = node_stat(fs, node, &st);
        if (!ret && !node_name(fs, node, &ref)) {
            ret = -ESTALE;
        }
        if (!ret) {
            ret = node_dirfd(fs, ref.dir, &dirfd);
            if (!ret) {
                ret = readlinkat(dirfd->fd, ref.name, buf, size);
                if (ret < 0) {
                    ret = -errno;
                }
                dirfd_unref(dirfd);
            }
            node_unref(fs, ref.dir);
        }
    } else if (node->type == S_IFREG) {
        /* virtio-9p keeps the target in a regular file */
        fd = node_open(fs, node, O_META, &st);
        ret = fd;
        if (fd >= 0) {
            node_attr(fs, node, fd, &st, &attr);
            if (!S_ISLNK(attr.mode)) {
                ret = -EINVAL;
            } else {
                ret = pread(fd, buf, size, 0);
                if (ret < 0) {
                    ret = -errno;
                }
            }
            close(fd);
        }
    } else {
        ret = -EINVAL;
    }
    node_unref(fs, node);
    return ret;
}

/* Files */

static int node_opened(VirtIOFSHost *fs, Node *node, int fd, VirtIOFSOpen *o)
{
    struct stat st;

    if (fstat(fd, &st) < 0) {
        return -errno;
    }
    QEMU_LOCK_GUARD(&fs->lock);
    o->unchanged = node->opened && st.st_size == node->opened_size &&
                   timespec_equal(&st.st_mtimespec, &node->opened_mtime) &&
                   timespec_equal(&st.st_ctimespec, &node->opened_ctime);
    node->opened = true;
    node->opened_size = st.st_size;
    node->opened_mtime = st.st_mtimespec;
    node->opened_ctime = st.st_ctimespec;
    return 0;
}

int virtio_fs_host_open(VirtIOFSHost *fs, uint64_t nodeid, VirtIOFSOpen *o)
{
    Node *node;
    VirtIOFSHandle *h;
    struct stat st;
    bool append = o->append;
    int fd, ret;

    if (fs->readonly && (o->access != O_RDONLY || o->truncate)) {
        return -EROFS;
    }
    node = node_get(fs, nodeid);
    if (!node) {
        return -ESTALE;
    }
    if (node->type != S_IFREG) {
        ret = node->type == S_IFDIR ? -EISDIR : -ENXIO;
        goto out;
    }

    fd = node_open(fs, node, o->access | (o->append ? O_APPEND : 0), &st);
    if (fd == -ESTALE) {
        /* Removed, but still open: the best there is is the same open file */
        h = node_handle(fs, node, o->access);
        if (h) {
            fd = fcntl(h->fd, F_DUPFD_CLOEXEC, 0);
            fd = fd < 0 ? -errno : fd;
            append = append && h->append;
            handle_unref(fs, h);
        }
    }
    if (fd < 0) {
        ret = fd;
        goto out;
    }

    ret = 0;
    if (o->truncate) {
        /* Linux allows this for files that are opened to be read, too */
        ret = node_set_size(fs, node, o->access == O_RDONLY ? -1 : fd, 0,
                            o->kill_suidgid);
    }
    if (!ret) {
        ret = node_opened(fs, node, fd, o);
    }
    if (ret) {
        close(fd);
    } else {
        ret = handle_new(fs, node, fd, o->access, append, &o->fh);
    }
out:
    node_unref(fs, node);
    return ret;
}

int virtio_fs_host_create(VirtIOFSHost *fs, uint64_t parent, const char *name,
                          const VirtIOFSCreds *creds, VirtIOFSOpen *o,
                          VirtIOFSEntry *e)
{
    VirtIOFSCreds file_creds = *creds;
    DirFd *dirfd;
    Node *dir, *node;
    int fd, ret = entry_begin(fs, parent, name, true, &dir, &dirfd);

    if (ret) {
        return ret;
    }
    file_creds.mode = S_IFREG | (creds->mode & 07777);
    fd = entry_create(fs, dir, dirfd->fd, name,
                      o->access | (o->append ? O_APPEND : 0), &file_creds,
                      NULL, &node, e);
    if (fd >= 0) {
        ret = node_opened(fs, node, fd, o);
        if (ret) {
            close(fd);
        } else {
            ret = handle_new(fs, node, fd, o->access, o->append, &o->fh);
        }
        node_unref(fs, node);
    } else if (fd == -EEXIST && !o->exclusive) {
        ret = entry_lookup(fs, dir, dirfd->fd, name, e);
        if (!ret) {
            ret = virtio_fs_host_open(fs, e->nodeid, o);
            if (!ret && o->truncate) {
                ret = virtio_fs_host_getattr(fs, e->nodeid, &e->attr);
                if (ret) {
                    virtio_fs_host_release(fs, o->fh);
                }
            }
        } else {
            goto out;
        }
    } else {
        ret = fd;
        goto out;
    }
    if (ret) {
        virtio_fs_host_forget(fs, e->nodeid, 1);
    }
out:
    entry_end(fs, dir, dirfd);
    return ret;
}

int virtio_fs_host_opendir(VirtIOFSHost *fs, uint64_t nodeid, uint64_t *fh)
{
    Node *node = node_get(fs, nodeid);
    struct stat st;
    int ret;

    if (!node) {
        return -ESTALE;
    }
    if (node->type != S_IFDIR) {
        ret = -ENOTDIR;
    } else {
        ret = node_open(fs, node, O_RDONLY | O_DIRECTORY, &st);
        if (ret >= 0) {
            ret = handle_new(fs, node, ret, O_RDONLY, false, fh);
        }
    }
    node_unref(fs, node);
    return ret;
}

int virtio_fs_host_release(VirtIOFSHost *fs, uint64_t fh)
{
    VirtIOFSHandle *h;

    WITH_QEMU_LOCK_GUARD(&fs->lock) {
        h = g_hash_table_lookup(fs->handles, &fh);
        if (!h) {
            return -EBADF;
        }
        g_hash_table_remove(fs->handles, &fh);
        QLIST_REMOVE(h, next);
    }
    handle_unref(fs, h);
    return 0;
}

int virtio_fs_host_fsync(VirtIOFSHost *fs, uint64_t fh)
{
    VirtIOFSHandle *h = handle_get(fs, fh, false) ?: handle_get(fs, fh, true);
    int ret;

    if (!h) {
        return -EBADF;
    }
    ret = fsync(h->fd) < 0 ? -errno : 0;
    handle_unref(fs, h);
    return ret;
}

ssize_t virtio_fs_host_read(VirtIOFSHost *fs, uint64_t fh,
                            const struct iovec *iov, int iovcnt,
                            uint64_t offset)
{
    VirtIOFSHandle *h = handle_get(fs, fh, false);
    ssize_t ret;

    if (!h) {
        return -EBADF;
    }
    ret = RETRY_ON_EINTR(preadv(h->fd, iov, iovcnt, offset));
    if (ret < 0) {
        ret = -errno;
    }
    handle_unref(fs, h);
    return ret;
}

ssize_t virtio_fs_host_write(VirtIOFSHost *fs, uint64_t fh,
                             const struct iovec *iov, int iovcnt,
                             uint64_t offset, bool append, bool kill_suidgid)
{
    VirtIOFSHandle *h = handle_get(fs, fh, false);
    ssize_t ret;
    int err;

    if (!h) {
        return -EBADF;
    }
    /* Only without an offset does Darwin write at the end */
    ret = append && h->append
        ? RETRY_ON_EINTR(writev(h->fd, iov, iovcnt))
        : RETRY_ON_EINTR(pwritev(h->fd, iov, iovcnt, offset));
    if (ret < 0) {
        ret = -errno;
    } else {
        err = node_kill_privileges(fs, h->node, h->fd, kill_suidgid);
        if (err) {
            ret = err;
        }
    }
    handle_unref(fs, h);
    return ret;
}

/* Zero a range that is inside of the file */
static int file_zero(int fd, uint64_t start, uint64_t end)
{
    g_autofree uint8_t *zeroes = NULL;
    uint64_t hole_start, hole_end;
    struct statfs sfs;

    if (fstatfs(fd, &sfs) < 0) {
        return -errno;
    }
    if (!is_power_of_2(sfs.f_bsize) || sfs.f_bsize > 1 * MiB) {
        return -EOPNOTSUPP;
    }
    hole_start = MIN(ROUND_UP(start, sfs.f_bsize), end);
    hole_end = MAX(ROUND_DOWN(end, sfs.f_bsize), hole_start);
    if (hole_start < hole_end) {
        struct fpunchhole hole = {
            .fp_offset = hole_start,
            .fp_length = hole_end - hole_start,
        };

        if (fcntl(fd, F_PUNCHHOLE, &hole) < 0) {
            return errno == ENOSPC ? -errno : -EOPNOTSUPP;
        }
    }

    zeroes = g_malloc0(sfs.f_bsize);
    if (start < hole_start &&
        pwrite(fd, zeroes, hole_start - start, start) < 0) {
        return -errno;
    }
    if (hole_end < end && pwrite(fd, zeroes, end - hole_end, hole_end) < 0) {
        return -errno;
    }
    return 0;
}

int virtio_fs_host_fallocate(VirtIOFSHost *fs, uint64_t fh, unsigned mode,
                             uint64_t offset, uint64_t length,
                             bool kill_suidgid)
{
    bool keep_size = mode & VIRTIO_FS_FALLOC_KEEP_SIZE;
    VirtIOFSHandle *h;
    uint64_t end, size, allocated;
    struct stat st;
    int ret = 0;

    if (!length || uadd64_overflow(offset, length, &end)) {
        return -EINVAL;
    }
    if (end > INT64_MAX) {
        return -EFBIG;
    }
    h = handle_get(fs, fh, false);
    if (!h || h->access == O_RDONLY) {
        ret = -EBADF;
        goto out;
    }
    if (fstat(h->fd, &st) < 0) {
        ret = -errno;
        goto out;
    }
    size = st.st_size;

    switch (mode & ~VIRTIO_FS_FALLOC_KEEP_SIZE) {
    case 0:
        allocated = (uint64_t)st.st_blocks * 512;
        if (end > size && end > allocated) {
            fstore_t store = {
                .fst_flags = F_ALLOCATEALL,
                .fst_posmode = F_PEOFPOSMODE,
                .fst_length = end - allocated,
            };

            /* As good as it gets where this does not exist */
            if (fcntl(h->fd, F_PREALLOCATE, &store) < 0 && errno == ENOSPC) {
                ret = -errno;
            }
        }
        break;
    case VIRTIO_FS_FALLOC_PUNCH_HOLE:
        if (!keep_size) {
            ret = -EOPNOTSUPP;
            break;
        }
        /* fall through */
    case VIRTIO_FS_FALLOC_ZERO_RANGE:
        if (offset < size) {
            ret = file_zero(h->fd, offset, MIN(end, size));
        }
        break;
    default:
        ret = -EOPNOTSUPP;
        break;
    }

    /* The host may have written to the file meanwhile.  Do not cut it off. */
    if (!ret && !keep_size && end > size &&
        (fstat(h->fd, &st) < 0 ||
         (end > st.st_size && ftruncate(h->fd, end) < 0))) {
        ret = -errno;
    }
    if (!ret) {
        ret = node_kill_privileges(fs, h->node, h->fd, kill_suidgid);
    }
out:
    handle_unref(fs, h);
    return ret;
}

int virtio_fs_host_lseek(VirtIOFSHost *fs, uint64_t fh, int64_t offset,
                         int whence, uint64_t *result)
{
    VirtIOFSHandle *h = handle_get(fs, fh, false);
    off_t pos;
    int ret = 0;

    if (!h) {
        return -EBADF;
    }
    pos = lseek(h->fd, offset, whence);
    if (pos >= 0) {
        *result = pos;
    } else if (offset < 0 && (whence == SEEK_DATA || whence == SEEK_HOLE)) {
        ret = -ENXIO;           /* as on Linux */
    } else {
        ret = -errno;
    }
    handle_unref(fs, h);
    return ret;
}

/* Listing directories */

static int dir_list_read(VirtIOFSHost *fs, VirtIOFSHandle *h)
{
    DirList list = {
        .data = g_byte_array_new(),
        .index = g_array_new(false, false, sizeof(uint32_t)),
    };
    struct dirent *d;
    DIR *dir = NULL;
    size_t total;
    int fd, ret = 0;

    dir_list_clear(fs, &h->list);

    /* Has its own position, other than a duplicate of h->fd */
    fd = openat(h->fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0) {
        dir = fdopendir(fd);
    }
    if (!dir) {
        ret = -errno;
        if (fd >= 0) {
            close(fd);
        }
        goto fail;
    }
    WITH_QEMU_LOCK_GUARD(&fs->lock) {
        total = fs->dir_list_bytes;
    }
    for (;;) {
        DirListEntry entry = { };
        uint32_t pos = QEMU_ALIGN_UP(list.data->len, 8);
        size_t name_size;

        errno = 0;
        d = readdir(dir);
        if (!d) {
            ret = -errno;
            break;
        }
        entry.ino = d->d_ino;
        entry.type = d->d_type;
        name_size = strlen(d->d_name) + 1;
        if (total + pos + sizeof(entry) + name_size > DIR_LIST_BYTES_MAX) {
            ret = -ENOMEM;
            break;
        }
        g_byte_array_set_size(list.data, pos);
        g_byte_array_append(list.data, (void *)&entry,
                            offsetof(DirListEntry, name));
        g_byte_array_append(list.data, (void *)d->d_name, name_size);
        g_array_append_val(list.index, pos);
    }
    closedir(dir);
    if (ret) {
        goto fail;
    }

    WITH_QEMU_LOCK_GUARD(&fs->lock) {
        fs->dir_list_bytes += list.data->len;
    }
    h->list = list;
    return 0;

fail:
    g_byte_array_unref(list.data);
    g_array_unref(list.index);
    return ret;
}

/* A regular file may stand for something else */
static uint32_t dirent_type(VirtIOFSHost *fs, Node *dir, ino_t ino)
{
    g_autofree char *list = NULL;
    Ownership own = { };
    XattrSource src;
    ssize_t len;

    if (!xattr_source_by_id(fs, dir->key.dev, ino, &src)) {
        return DT_UNKNOWN;
    }
    len = xattr_list_all(&src, &list);
    if (len < 0) {
        return DT_UNKNOWN;
    }
    if (xattr_list_has(list, len, OWN_MODE)) {
        own.has_mode = xattr_get_int(&src, OWN_MODE, &own.mode);
    }
    return ownership_has_type(&own, S_IFREG) ? IFTODT(own.mode & S_IFMT)
                                             : DT_REG;
}

int virtio_fs_host_readdir(VirtIOFSHost *fs, uint64_t fh, uint64_t pos,
                           bool entries, VirtIOFSDirentFunc *fn, void *opaque)
{
    VirtIOFSHandle *h = handle_get(fs, fh, true);
    int ret = 0;

    if (!h) {
        return -EBADF;
    }

    qemu_mutex_lock(&h->list_lock);
    if (pos == 0 || !h->list.data) {
        ret = dir_list_read(fs, h);
    }
    for (; !ret && pos < h->list.index->len; pos++) {
        const DirListEntry *d = (void *)
            (h->list.data->data + g_array_index(h->list.index, uint32_t, pos));
        VirtIOFSDirent dirent = {
            .ino = d->ino,
            .next = pos + 1,
            .type = d->type,
            .name = d->name,
        };
        VirtIOFSEntry e;
        bool looked_up = false;

        if (entries && name_is_valid(d->name)) {
            int err = entry_lookup(fs, h->node, h->fd, d->name, &e);

            if (err == -ENOENT) {
                continue;
            }
            looked_up = !err;
            if (looked_up) {
                dirent.ino = e.attr.ino;
                dirent.type = IFTODT(e.attr.mode);
            }
        } else if (d->type == DT_REG) {
            dirent.type = dirent_type(fs, h->node, d->ino);
        }
        if (!fn(opaque, &dirent, looked_up ? &e : NULL)) {
            if (looked_up) {
                virtio_fs_host_forget(fs, e.nodeid, 1);
            }
            break;
        }
    }
    qemu_mutex_unlock(&h->list_lock);
    handle_unref(fs, h);
    return ret;
}

/* Extended attributes */

/*
 * The guest's user attributes are the host's.  Those of the namespaces that
 * mean something to the guest's kernel are kept under another name, and the
 * host's own ones, such as com.apple.quarantine, are not visible.
 */
static int xattr_host_name(const char *name, char **result)
{
    if (strstart(name, "user.", NULL)) {
        if (strstart(name, OWN_PREFIX, NULL)) {
            return -EPERM;
        }
        *result = g_strdup(name);
    } else if (strstart(name, "security.", NULL) ||
               strstart(name, "trusted.", NULL)) {
        *result = g_strconcat(GUEST_XATTR_PREFIX, name, NULL);
    } else {
        return -EOPNOTSUPP;
    }
    if (strlen(*result) > XATTR_MAXNAMELEN) {
        g_clear_pointer(result, g_free);
        return -ERANGE;
    }
    return 0;
}

static const char *xattr_guest_name(const char *name)
{
    const char *guest_name;

    if (strstart(name, GUEST_XATTR_PREFIX, &guest_name)) {
        return *guest_name ? guest_name : NULL;
    }
    return strstart(name, "user.", NULL) && !strstart(name, OWN_PREFIX, NULL)
        ? name : NULL;
}

/* Get the list of attributes and, if @name is in there, its value */
static ssize_t node_xattr(VirtIOFSHost *fs, uint64_t nodeid, const char *name,
                          void *value, size_t size, char **list)
{
    Node *node = node_get(fs, nodeid);
    XattrSource src;
    struct stat st;
    NodeFd nfd = { .fd = -1 };
    ssize_t ret = 0;

    if (!node) {
        return -ESTALE;
    }
    /* Make sure that the file is still in the shared directory */
    ret = node_stat(fs, node, &st);
    if (!ret && (!xattr_source_by_id(fs, node->key.dev, node->key.ino, &src) ||
                 !st.st_nlink)) {
        ret = node_fd(fs, node, &nfd, &st);
        src.fd = nfd.fd;
    }
    if (!ret) {
        ret = xattr_list_all(&src, list);
        if (name && ret >= 0) {
            /* Darwin takes ten times as long to say that there is none */
            ret = xattr_list_has(*list, ret, name)
                ? xattr_get(&src, name, value, size) : -ENOATTR;
        }
        if (nfd.fd >= 0) {
            node_fd_put(fs, &nfd);
        }
    }
    node_unref(fs, node);
    return ret;
}

ssize_t virtio_fs_host_getxattr(VirtIOFSHost *fs, uint64_t nodeid,
                                const char *name, void *value, size_t size)
{
    g_autofree char *host_name = NULL;
    g_autofree char *list = NULL;
    int ret = xattr_host_name(name, &host_name);

    if (ret) {
        return ret == -EOPNOTSUPP ? ret : -ENOATTR;
    }
    return node_xattr(fs, nodeid, host_name, size ? value : NULL, size, &list);
}

ssize_t virtio_fs_host_listxattr(VirtIOFSHost *fs, uint64_t nodeid,
                                 char *list, size_t size)
{
    g_autofree char *host_list = NULL;
    ssize_t len = node_xattr(fs, nodeid, NULL, NULL, 0, &host_list);
    ssize_t total = 0;

    if (len < 0) {
        return len;
    }
    for (const char *name = host_list; name < host_list + len;
         name += strlen(name) + 1) {
        const char *guest_name = xattr_guest_name(name);
        size_t name_size;

        if (!guest_name) {
            continue;
        }
        name_size = strlen(guest_name) + 1;
        if (size) {
            if (total + name_size > size) {
                return -ERANGE;
            }
            memcpy(list + total, guest_name, name_size);
        }
        total += name_size;
    }
    return total <= XATTR_LIST_SIZE_MAX ? total : -E2BIG;
}

int virtio_fs_host_setxattr(VirtIOFSHost *fs, uint64_t nodeid,
                            const char *name, const void *value, size_t size,
                            unsigned flags)
{
    g_autofree char *host_name = NULL;
    int ret = xattr_host_name(name, &host_name);
    int host_flags = 0;
    struct stat st;
    NodeFd nfd;
    Node *node;

    if (ret) {
        return ret;
    }
    if (fs->readonly) {
        return -EROFS;
    }
    if (flags & VIRTIO_FS_XATTR_CREATE) {
        host_flags |= XATTR_CREATE;
    }
    if (flags & VIRTIO_FS_XATTR_REPLACE) {
        host_flags |= XATTR_REPLACE;
    }

    node = node_get(fs, nodeid);
    if (!node) {
        return -ESTALE;
    }
    ret = node_fd(fs, node, &nfd, &st);
    if (!ret) {
        if (!strcmp(host_name, CAPABILITY_XATTR)) {
            qatomic_set(&node->has_capability, true);
        }
        ret = fsetxattr(nfd.fd, host_name, value, size, 0, host_flags) < 0
            ? -errno : 0;
        node_fd_put(fs, &nfd);
    }
    node_unref(fs, node);
    return ret;
}

int virtio_fs_host_removexattr(VirtIOFSHost *fs, uint64_t nodeid,
                               const char *name)
{
    g_autofree char *host_name = NULL;
    int ret = xattr_host_name(name, &host_name);
    struct stat st;
    NodeFd nfd;
    Node *node;

    if (ret) {
        return ret;
    }
    if (fs->readonly) {
        return -EROFS;
    }
    node = node_get(fs, nodeid);
    if (!node) {
        return -ESTALE;
    }
    ret = node_fd(fs, node, &nfd, &st);
    if (!ret) {
        ret = fremovexattr(nfd.fd, host_name, 0) < 0 ? -errno : 0;
        node_fd_put(fs, &nfd);
    }
    node_unref(fs, node);
    return ret;
}
