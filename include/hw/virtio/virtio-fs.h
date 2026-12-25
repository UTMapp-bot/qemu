/*
 * Built-in virtio-fs device
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef QEMU_VIRTIO_FS_H
#define QEMU_VIRTIO_FS_H

#include "hw/virtio/virtio.h"
#include "qom/object.h"

#define TYPE_VIRTIO_FS "virtio-fs-device"
OBJECT_DECLARE_SIMPLE_TYPE(VirtIOFS, VIRTIO_FS)

typedef struct VirtIOFSConf {
    char *tag;
    char *path;
    char *cache;
    bool readonly;
    uint32_t uid;
    uint32_t gid;
    uint16_t num_request_queues;
    uint16_t queue_size;
} VirtIOFSConf;

struct VirtIOFS {
    /*< private >*/
    VirtIODevice parent_obj;
    VirtIOFSConf conf;
    struct VirtIOFSPool *pool;
    VirtQueue *hiprio_vq;
    VirtQueue **req_vqs;
    Error *migration_blocker;
    unsigned n_starting;        /* requests that start a session */
};

#endif
