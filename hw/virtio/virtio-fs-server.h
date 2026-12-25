/*
 * FUSE server of the built-in virtio-fs device
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_VIRTIO_VIRTIO_FS_SERVER_H
#define HW_VIRTIO_VIRTIO_FS_SERVER_H

#include "qemu/iov.h"
#include "virtio-fs-host.h"

typedef struct VirtIOFSServer VirtIOFSServer;

/* How long, and what of the files, the guest may cache */
typedef enum VirtIOFSCache {
    VIRTIO_FS_CACHE_AUTO,       /* briefly; see changes when opening a file */
    VIRTIO_FS_CACHE_ALWAYS,     /* the host does not change anything */
    VIRTIO_FS_CACHE_NEVER,      /* nothing, always ask the host */
} VirtIOFSCache;

VirtIOFSServer *virtio_fs_server_new(const VirtIOFSHostConfig *cfg,
                                     VirtIOFSCache cache, Error **errp);
void virtio_fs_server_free(VirtIOFSServer *s);

/* End the session.  No request may be in progress. */
void virtio_fs_server_reset(VirtIOFSServer *s);

/* Whether the guest has started a session, that is, mounted the directory */
bool virtio_fs_server_in_session(VirtIOFSServer *s);

/* Whether the request in @out_sg, if it is one, starts a session */
bool virtio_fs_server_starts_session(const struct iovec *out_sg,
                                     unsigned out_num);

/*
 * Carry out the request in @out_sg, and write the reply to @in_sg.  Returns
 * the length of the reply, which is 0 for requests that have none.  Several
 * requests may be handled at the same time, by different threads.  The guest
 * can change either buffer at any time.
 */
size_t virtio_fs_server_handle(VirtIOFSServer *s,
                               const struct iovec *out_sg, unsigned out_num,
                               const struct iovec *in_sg, unsigned in_num);

/* The reply for a request that is not to be carried out, with a host errno */
size_t virtio_fs_server_reject(const struct iovec *out_sg, unsigned out_num,
                               const struct iovec *in_sg, unsigned in_num,
                               int err);

#endif
