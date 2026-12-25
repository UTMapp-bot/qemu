/*
 * Built-in virtio-fs device
 *
 * Shares a directory of the host with the guest.  Unlike vhost-user-fs, this
 * needs neither another process nor guest memory that can be shared with one.
 *
 * Requests are taken off the queues where the guest notifies the device, and
 * carried out by a pool of threads, because any access to a file may take
 * long.  The thread also returns the finished request to the guest.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/iov.h"
#include "qemu/lockable.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qemu/rcu.h"
#include "qemu/thread.h"
#include "hw/core/qdev-properties.h"
#include "hw/virtio/virtio-access.h"
#include "hw/virtio/virtio-fs.h"
#include "migration/blocker.h"
#include "migration/vmstate.h"
#include "standard-headers/linux/virtio_fs.h"
#include "virtio-fs-server.h"

/* More do not help, as the file system of the host becomes the bottleneck */
#define MAX_THREADS 8

typedef struct VirtIOFSReq {
    VirtQueueElement elem;      /* must be first */
    VirtQueue *vq;
    bool starts_session;
    size_t len;                 /* of the reply */
    QSIMPLEQ_ENTRY(VirtIOFSReq) next;
} VirtIOFSReq;

typedef QSIMPLEQ_HEAD(, VirtIOFSReq) VirtIOFSReqList;

/*
 * What the threads work with.  They may still be waiting for the BQL, with
 * nothing to do, when the device goes away, so this stays until they are gone.
 */
typedef struct VirtIOFSPool {
    int refs;                   /* atomic */
    VirtIOFS *fs;               /* protected by the BQL; NULL when it is gone */
    VirtIOFSServer *server;

    QemuMutex lock;
    QemuCond work;              /* there are requests, or stop is set */
    QemuCond idle;              /* n_running has become 0 */
    VirtIOFSReqList todo;
    VirtIOFSReqList done;
    unsigned n_threads;
    unsigned n_waiting;         /* threads that wait for work */
    unsigned n_todo;
    unsigned n_running;         /* requests that a thread carries out */
    bool stop;
} VirtIOFSPool;

static void virtio_fs_pool_unref(VirtIOFSPool *pool)
{
    if (qatomic_fetch_dec(&pool->refs) == 1) {
        virtio_fs_server_free(pool->server);
        qemu_cond_destroy(&pool->idle);
        qemu_cond_destroy(&pool->work);
        qemu_mutex_destroy(&pool->lock);
        g_free(pool);
    }
}

/* Return finished requests to the guest, whichever thread finished them */
static void virtio_fs_complete(VirtIOFSPool *pool)
{
    VirtIOFSReqList done;
    VirtIOFSReq *req, *next;
    VirtIOFS *fs;

    BQL_LOCK_GUARD();
    fs = pool->fs;
    WITH_QEMU_LOCK_GUARD(&pool->lock) {
        QSIMPLEQ_INIT(&done);
        QSIMPLEQ_CONCAT(&done, &pool->done);
    }
    QSIMPLEQ_FOREACH_SAFE(req, &done, next, next) {
        VirtQueue *vq = req->vq;

        virtqueue_push(vq, &req->elem, req->len);
        fs->n_starting -= req->starts_session;
        g_free(req);
        if (!next || next->vq != vq) {
            virtio_notify(VIRTIO_DEVICE(fs), vq);
        }
    }
    if (fs && fs->migration_blocker && !fs->n_starting &&
        !virtio_fs_server_in_session(pool->server)) {
        migrate_del_blocker(&fs->migration_blocker);
    }
}

static void *virtio_fs_thread(void *opaque)
{
    VirtIOFSPool *pool = opaque;
    VirtIOFSReq *req;

    rcu_register_thread();
    qemu_mutex_lock(&pool->lock);
    for (;;) {
        while (!pool->stop && QSIMPLEQ_EMPTY(&pool->todo)) {
            pool->n_waiting++;
            qemu_cond_wait(&pool->work, &pool->lock);
            pool->n_waiting--;
        }
        if (pool->stop) {
            break;
        }
        req = QSIMPLEQ_FIRST(&pool->todo);
        QSIMPLEQ_REMOVE_HEAD(&pool->todo, next);
        pool->n_todo--;
        pool->n_running++;
        qemu_mutex_unlock(&pool->lock);

        req->len = virtio_fs_server_handle(pool->server,
                                           req->elem.out_sg, req->elem.out_num,
                                           req->elem.in_sg, req->elem.in_num);

        qemu_mutex_lock(&pool->lock);
        QSIMPLEQ_INSERT_TAIL(&pool->done, req, next);
        if (--pool->n_running == 0) {
            qemu_cond_broadcast(&pool->idle);
        }
        qemu_mutex_unlock(&pool->lock);

        virtio_fs_complete(pool);
        qemu_mutex_lock(&pool->lock);
    }
    qemu_mutex_unlock(&pool->lock);
    virtio_fs_pool_unref(pool);
    rcu_unregister_thread();
    return NULL;
}

static void virtio_fs_submit(VirtIOFSPool *pool, VirtIOFSReq *req)
{
    QemuThread thread;

    QEMU_LOCK_GUARD(&pool->lock);
    QSIMPLEQ_INSERT_TAIL(&pool->todo, req, next);
    pool->n_todo++;
    if (pool->n_todo <= pool->n_waiting) {
        qemu_cond_signal(&pool->work);
    } else if (pool->n_threads < MAX_THREADS) {
        pool->n_threads++;
        qatomic_inc(&pool->refs);
        qemu_thread_create(&thread, "virtio-fs", virtio_fs_thread, pool,
                           QEMU_THREAD_DETACHED);
    }
}

/* Drop the requests of a queue, or of all, and return how many there were */
static unsigned virtio_fs_discard(VirtIOFSPool *pool, VirtIOFSReqList *list,
                                  VirtQueue *vq)
{
    VirtIOFSReqList keep = QSIMPLEQ_HEAD_INITIALIZER(keep);
    VirtIOFSReq *req;
    unsigned n = 0;

    while ((req = QSIMPLEQ_FIRST(list))) {
        QSIMPLEQ_REMOVE_HEAD(list, next);
        if (vq && req->vq != vq) {
            QSIMPLEQ_INSERT_TAIL(&keep, req, next);
            continue;
        }
        virtqueue_detach_element(req->vq, &req->elem, 0);
        pool->fs->n_starting -= req->starts_session;
        g_free(req);
        n++;
    }
    QSIMPLEQ_CONCAT(list, &keep);
    return n;
}

/*
 * Drop the requests of a queue, or of all queues if @vq is NULL.  Those that
 * are being carried out have to finish.
 */
static void virtio_fs_drain(VirtIOFSPool *pool, VirtQueue *vq)
{
    QEMU_LOCK_GUARD(&pool->lock);
    pool->n_todo -= virtio_fs_discard(pool, &pool->todo, vq);
    while (pool->n_running) {
        /* The threads take the BQL only after they are done */
        qemu_cond_wait(&pool->idle, &pool->lock);
    }
    virtio_fs_discard(pool, &pool->done, vq);
}

/* The state of a session is not migrated, so there must be none */
static int virtio_fs_block_migration(VirtIOFS *fs)
{
    if (fs->migration_blocker) {
        return 0;
    }
    error_setg(&fs->migration_blocker,
               "Migration is disabled while the guest has the directory '%s' "
               "mounted (virtio-fs tag '%s')", fs->conf.path, fs->conf.tag);
    return migrate_add_blocker(&fs->migration_blocker, NULL);
}

static void virtio_fs_handle_output(VirtIODevice *vdev, VirtQueue *vq)
{
    VirtIOFS *fs = VIRTIO_FS(vdev);
    VirtIOFSReq *req;

    while ((req = virtqueue_pop(vq, sizeof(VirtIOFSReq)))) {
        VirtQueueElement *elem = &req->elem;

        req->vq = vq;
        req->starts_session = false;
        if (virtio_fs_server_starts_session(elem->out_sg, elem->out_num)) {
            int ret = virtio_fs_block_migration(fs);

            if (ret < 0) {
                size_t len = virtio_fs_server_reject(elem->out_sg,
                                                     elem->out_num,
                                                     elem->in_sg, elem->in_num,
                                                     -ret);

                virtqueue_push(vq, elem, len);
                virtio_notify(vdev, vq);
                g_free(req);
                continue;
            }
            req->starts_session = true;
            fs->n_starting++;
        }
        virtio_fs_submit(fs->pool, req);
    }
}

static void virtio_fs_reset(VirtIODevice *vdev)
{
    VirtIOFS *fs = VIRTIO_FS(vdev);

    virtio_fs_drain(fs->pool, NULL);
    virtio_fs_server_reset(fs->pool->server);
    migrate_del_blocker(&fs->migration_blocker);
}

static void virtio_fs_queue_reset(VirtIODevice *vdev, uint32_t queue_index)
{
    VirtIOFS *fs = VIRTIO_FS(vdev);

    virtio_fs_drain(fs->pool, virtio_get_queue(vdev, queue_index));
}

static uint64_t virtio_fs_get_features(VirtIODevice *vdev, uint64_t features,
                                       Error **errp)
{
    return features;
}

static void virtio_fs_get_config(VirtIODevice *vdev, uint8_t *config)
{
    VirtIOFS *fs = VIRTIO_FS(vdev);
    struct virtio_fs_config cfg = { };

    memcpy(cfg.tag, fs->conf.tag, MIN(strlen(fs->conf.tag), sizeof(cfg.tag)));
    virtio_stl_p(vdev, &cfg.num_request_queues, fs->conf.num_request_queues);
    memcpy(config, &cfg, sizeof(cfg));
}

static void virtio_fs_device_realize(DeviceState *dev, Error **errp)
{
    VirtIODevice *vdev = VIRTIO_DEVICE(dev);
    VirtIOFS *fs = VIRTIO_FS(dev);
    VirtIOFSHostConfig host = {
        .path = fs->conf.path,
        .readonly = fs->conf.readonly,
        .has_uid = fs->conf.uid != UINT32_MAX,
        .has_gid = fs->conf.gid != UINT32_MAX,
        .uid = fs->conf.uid,
        .gid = fs->conf.gid,
    };
    VirtIOFSCache cache = VIRTIO_FS_CACHE_AUTO;
    VirtIOFSServer *server;
    VirtIOFSPool *pool;

    if (!fs->conf.tag || !*fs->conf.tag) {
        error_setg(errp, "missing property 'tag'");
        return;
    }
    if (strlen(fs->conf.tag) >
        sizeof_field(struct virtio_fs_config, tag)) {
        error_setg(errp, "property 'tag' must be %zu bytes or less",
                   sizeof_field(struct virtio_fs_config, tag));
        return;
    }
    if (!fs->conf.path) {
        error_setg(errp, "missing property 'path'");
        return;
    }
    if (!g_strcmp0(fs->conf.cache, "always")) {
        cache = VIRTIO_FS_CACHE_ALWAYS;
    } else if (!g_strcmp0(fs->conf.cache, "never")) {
        cache = VIRTIO_FS_CACHE_NEVER;
    } else if (fs->conf.cache && strcmp(fs->conf.cache, "auto")) {
        error_setg(errp, "property 'cache' must be auto, always or never");
        return;
    }
    if (!fs->conf.num_request_queues ||
        fs->conf.num_request_queues > VIRTIO_QUEUE_MAX - 1) {
        error_setg(errp, "num-request-queues must be between 1 and %d",
                   VIRTIO_QUEUE_MAX - 1);
        return;
    }
    if (!is_power_of_2(fs->conf.queue_size) || fs->conf.queue_size < 4 ||
        fs->conf.queue_size > VIRTQUEUE_MAX_SIZE) {
        error_setg(errp, "queue-size must be a power of 2 between 4 and %d",
                   VIRTQUEUE_MAX_SIZE);
        return;
    }

    server = virtio_fs_server_new(&host, cache, errp);
    if (!server) {
        return;
    }

    pool = g_new0(VirtIOFSPool, 1);
    pool->refs = 1;
    pool->fs = fs;
    pool->server = server;
    qemu_mutex_init(&pool->lock);
    qemu_cond_init(&pool->work);
    qemu_cond_init(&pool->idle);
    QSIMPLEQ_INIT(&pool->todo);
    QSIMPLEQ_INIT(&pool->done);
    fs->pool = pool;

    virtio_init(vdev, VIRTIO_ID_FS, sizeof(struct virtio_fs_config));
    fs->hiprio_vq = virtio_add_queue(vdev, fs->conf.queue_size,
                                     virtio_fs_handle_output);
    fs->req_vqs = g_new(VirtQueue *, fs->conf.num_request_queues);
    for (int i = 0; i < fs->conf.num_request_queues; i++) {
        fs->req_vqs[i] = virtio_add_queue(vdev, fs->conf.queue_size,
                                          virtio_fs_handle_output);
    }
}

static void virtio_fs_device_unrealize(DeviceState *dev)
{
    VirtIODevice *vdev = VIRTIO_DEVICE(dev);
    VirtIOFS *fs = VIRTIO_FS(dev);
    VirtIOFSPool *pool = g_steal_pointer(&fs->pool);

    virtio_fs_drain(pool, NULL);
    migrate_del_blocker(&fs->migration_blocker);
    pool->fs = NULL;
    WITH_QEMU_LOCK_GUARD(&pool->lock) {
        pool->stop = true;
        qemu_cond_broadcast(&pool->work);
    }
    virtio_fs_pool_unref(pool);

    for (int i = 0; i < fs->conf.num_request_queues; i++) {
        virtio_delete_queue(fs->req_vqs[i]);
    }
    g_clear_pointer(&fs->req_vqs, g_free);
    virtio_delete_queue(fs->hiprio_vq);
    virtio_cleanup(vdev);
}

static const VMStateDescription vmstate_virtio_fs = {
    .name = "virtio-fs",
    .minimum_version_id = 1,
    .version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_VIRTIO_DEVICE,
        VMSTATE_END_OF_LIST()
    },
};

static const Property virtio_fs_properties[] = {
    DEFINE_PROP_STRING("tag", VirtIOFS, conf.tag),
    DEFINE_PROP_STRING("path", VirtIOFS, conf.path),
    DEFINE_PROP_BOOL("readonly", VirtIOFS, conf.readonly, false),
    DEFINE_PROP_STRING("cache", VirtIOFS, conf.cache),
    /* The owner that the guest sees for files that QEMU's user owns */
    DEFINE_PROP_UINT32("uid", VirtIOFS, conf.uid, UINT32_MAX),
    DEFINE_PROP_UINT32("gid", VirtIOFS, conf.gid, UINT32_MAX),
    DEFINE_PROP_UINT16("num-request-queues", VirtIOFS,
                       conf.num_request_queues, 1),
    /* A request has at most as many pages as this, less the headers */
    DEFINE_PROP_UINT16("queue-size", VirtIOFS, conf.queue_size,
                       VIRTQUEUE_MAX_SIZE),
};

static void virtio_fs_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    VirtioDeviceClass *vdc = VIRTIO_DEVICE_CLASS(klass);

    dc->desc = "Shared directory (virtio-fs)";
    device_class_set_props(dc, virtio_fs_properties);
    dc->vmsd = &vmstate_virtio_fs;
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
    vdc->realize = virtio_fs_device_realize;
    vdc->unrealize = virtio_fs_device_unrealize;
    vdc->get_features = virtio_fs_get_features;
    vdc->get_config = virtio_fs_get_config;
    vdc->reset = virtio_fs_reset;
    vdc->queue_reset = virtio_fs_queue_reset;
}

static const TypeInfo virtio_fs_info = {
    .name = TYPE_VIRTIO_FS,
    .parent = TYPE_VIRTIO_DEVICE,
    .instance_size = sizeof(VirtIOFS),
    .class_init = virtio_fs_class_init,
    .secure = true,
};

static void virtio_fs_register_types(void)
{
    type_register_static(&virtio_fs_info);
}

type_init(virtio_fs_register_types)
