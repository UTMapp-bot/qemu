/*
 * QTest testcase for the built-in virtio-fs device
 *
 * What the requests do is covered by tests/unit/test-virtio-fs.c.  This is
 * about the device: its queues, and requests that are cut short.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qemu/bswap.h"
#include "qemu/module.h"
#include "libqos/qgraph.h"
#include "libqos/virtio.h"
#include "libqos/virtio-pci.h"
#include "standard-headers/linux/fuse.h"
#include "standard-headers/linux/virtio_fs.h"
#include "standard-headers/linux/virtio_ids.h"
#include "standard-headers/linux/virtio_pci.h"

#define TIMEOUT_US (30 * 1000 * 1000)
#define REPLY_SIZE 4096
#define HIPRIO_QUEUE 0
#define REQUEST_QUEUE 1

typedef struct QVirtioFS {
    QVirtioPCIDevice pci_vdev;
} QVirtioFS;

static void *virtio_fs_get_driver(void *object, const char *interface)
{
    QVirtioFS *fs = object;

    if (!g_strcmp0(interface, "pci-device")) {
        return fs->pci_vdev.pdev;
    }
    if (!g_strcmp0(interface, "virtio")) {
        return &fs->pci_vdev.vdev;
    }
    if (!g_strcmp0(interface, "virtio-fs")) {
        return fs;
    }
    fprintf(stderr, "%s not present in virtio-fs-pci\n", interface);
    g_assert_not_reached();
}

static void *virtio_fs_pci_create(void *pci_bus, QGuestAllocator *alloc,
                                  void *addr)
{
    QVirtioFS *fs = g_new0(QVirtioFS, 1);

    virtio_pci_init(&fs->pci_vdev, pci_bus, addr);
    fs->pci_vdev.obj.get_driver = virtio_fs_get_driver;
    return &fs->pci_vdev.obj;
}

static void start(QVirtioDevice *dev, QGuestAllocator *alloc,
                  QVirtQueue *vqs[2])
{
    uint64_t features;

    qvirtio_reset(dev);
    qvirtio_set_acknowledge(dev);
    qvirtio_set_driver(dev);
    features = qvirtio_get_features(dev);
    features &= ~(QVIRTIO_F_BAD_FEATURE | (1ull << VIRTIO_RING_F_EVENT_IDX));
    qvirtio_set_features(dev, features);
    vqs[HIPRIO_QUEUE] = qvirtqueue_setup(dev, alloc, HIPRIO_QUEUE);
    vqs[REQUEST_QUEUE] = qvirtqueue_setup(dev, alloc, REQUEST_QUEUE);
    qvirtio_set_driver_ok(dev);
}

static void stop(QVirtioDevice *dev, QGuestAllocator *alloc,
                 QVirtQueue *vqs[2])
{
    qvirtqueue_cleanup(dev->bus, vqs[HIPRIO_QUEUE], alloc);
    qvirtqueue_cleanup(dev->bus, vqs[REQUEST_QUEUE], alloc);
}

/* Queue a request.  The reply goes to the returned address. */
static uint64_t submit(QTestState *qts, QVirtioDevice *dev,
                       QGuestAllocator *alloc, QVirtQueue *vq, uint32_t opcode,
                       const void *arg, size_t size, uint32_t *free_head)
{
    struct fuse_in_header hdr = {
        .len = cpu_to_le32(sizeof(hdr) + size),
        .opcode = cpu_to_le32(opcode),
        .unique = cpu_to_le64(1),
        .nodeid = cpu_to_le64(1),
    };
    uint64_t addr = guest_alloc(alloc, sizeof(hdr) + size + REPLY_SIZE);
    uint64_t reply = addr + sizeof(hdr) + size;

    qtest_memwrite(qts, addr, &hdr, sizeof(hdr));
    qtest_memwrite(qts, addr + sizeof(hdr), arg, size);
    qtest_memset(qts, reply, 0xff, REPLY_SIZE);
    *free_head = qvirtqueue_add(qts, vq, addr, sizeof(hdr) + size, false,
                                true);
    qvirtqueue_add(qts, vq, reply, REPLY_SIZE, true, false);
    qvirtqueue_kick(qts, dev, vq, *free_head);
    return reply;
}

/* Queue requests that take a while, more than there are threads for them */
static void submit_slow(QTestState *qts, QVirtioDevice *dev,
                        QGuestAllocator *alloc, QVirtQueue *vq)
{
    struct fuse_syncfs_in arg = { };
    uint32_t free_head;

    for (int i = 0; i < 20; i++) {
        submit(qts, dev, alloc, vq, FUSE_SYNCFS, &arg, sizeof(arg),
               &free_head);
    }
}

static int32_t request(QTestState *qts, QVirtioDevice *dev,
                       QGuestAllocator *alloc, QVirtQueue *vq, uint32_t opcode,
                       const void *arg, size_t size)
{
    uint32_t free_head;
    uint64_t reply = submit(qts, dev, alloc, vq, opcode, arg, size,
                            &free_head);

    qvirtio_wait_used_elem(qts, dev, vq, free_head, NULL, TIMEOUT_US);
    return (int32_t)qtest_readl(qts, reply + 4);
}

static int32_t init_session(QTestState *qts, QVirtioDevice *dev,
                            QGuestAllocator *alloc, QVirtQueue *vq)
{
    struct fuse_init_in init = {
        .major = cpu_to_le32(FUSE_KERNEL_VERSION),
        .minor = cpu_to_le32(38),
    };

    return request(qts, dev, alloc, vq, FUSE_INIT, &init, sizeof(init));
}

static void test_requests(void *obj, void *data, QGuestAllocator *alloc)
{
    QVirtioFS *fs = obj;
    QVirtioDevice *dev = &fs->pci_vdev.vdev;
    QTestState *qts = fs->pci_vdev.pdev->bus->qts;
    QVirtQueue *vqs[2];

    start(dev, alloc, vqs);
    g_assert_cmpint(qvirtio_config_readb(dev, 0), ==, 's');
    g_assert_cmpint(qvirtio_config_readl(dev, 36), ==, 1);

    /* Only after the start of a session */
    g_assert_cmpint(request(qts, dev, alloc, vqs[REQUEST_QUEUE], FUSE_LOOKUP,
                            "none", 5), ==, -5);
    g_assert_cmpint(init_session(qts, dev, alloc, vqs[REQUEST_QUEUE]), ==, 0);
    g_assert_cmpint(request(qts, dev, alloc, vqs[REQUEST_QUEUE], FUSE_LOOKUP,
                            "none", 5), ==, -2);
    g_assert_cmpint(request(qts, dev, alloc, vqs[HIPRIO_QUEUE], FUSE_LOOKUP,
                            "none", 5), ==, -2);
    stop(dev, alloc, vqs);
}

static void test_reset(void *obj, void *data, QGuestAllocator *alloc)
{
    QVirtioFS *fs = obj;
    QVirtioDevice *dev = &fs->pci_vdev.vdev;
    QTestState *qts = fs->pci_vdev.pdev->bus->qts;
    QVirtQueue *vqs[2];

    for (int i = 0; i < 5; i++) {
        start(dev, alloc, vqs);
        g_assert_cmpint(init_session(qts, dev, alloc, vqs[REQUEST_QUEUE]), ==,
                        0);
        submit_slow(qts, dev, alloc, vqs[REQUEST_QUEUE]);
        /* The next start resets the device, with requests in progress */
        stop(dev, alloc, vqs);
    }
    start(dev, alloc, vqs);
    g_assert_cmpint(request(qts, dev, alloc, vqs[REQUEST_QUEUE], FUSE_LOOKUP,
                            "none", 5), ==, -5);
    stop(dev, alloc, vqs);
}

/* Reset one queue with requests in progress, and go on with the other */
static void test_queue_reset(void *obj, void *data, QGuestAllocator *alloc)
{
    QVirtioFS *fs = obj;
    QVirtioDevice *dev = &fs->pci_vdev.vdev;
    QPCIDevice *pdev = fs->pci_vdev.pdev;
    uint32_t cfg = fs->pci_vdev.common_cfg_offset;
    QTestState *qts = pdev->bus->qts;
    QVirtQueue *vqs[2];

    start(dev, alloc, vqs);
    g_assert_cmpint(init_session(qts, dev, alloc, vqs[HIPRIO_QUEUE]), ==, 0);
    for (int i = 0; i < 5; i++) {
        submit_slow(qts, dev, alloc, vqs[REQUEST_QUEUE]);
        qpci_io_writew(pdev, fs->pci_vdev.bar,
                       cfg + offsetof(struct virtio_pci_common_cfg,
                                      queue_select), REQUEST_QUEUE);
        qpci_io_writew(pdev, fs->pci_vdev.bar,
                       cfg + offsetof(struct virtio_pci_modern_common_cfg,
                                      queue_reset), 1);
        qvirtqueue_cleanup(dev->bus, vqs[REQUEST_QUEUE], alloc);
        vqs[REQUEST_QUEUE] = qvirtqueue_setup(dev, alloc, REQUEST_QUEUE);
        for (int j = 0; j < 2; j++) {
            g_assert_cmpint(request(qts, dev, alloc, vqs[j], FUSE_LOOKUP,
                                    "none", 5), ==, -2);
        }
    }
    stop(dev, alloc, vqs);
}

/* Requests without a reply buffer, without a header, and with part of one */
static void test_buffers(void *obj, void *data, QGuestAllocator *alloc)
{
    static const struct {
        uint32_t out;
        uint32_t in;
    } sizes[] = { { 40, 0 }, { 0, 16 }, { 1, 1 }, { 39, 16 }, { 40, 15 } };
    QVirtioFS *fs = obj;
    QVirtioDevice *dev = &fs->pci_vdev.vdev;
    QTestState *qts = fs->pci_vdev.pdev->bus->qts;
    QVirtQueue *vqs[2], *vq;
    uint64_t addr = guest_alloc(alloc, 4096);

    start(dev, alloc, vqs);
    vq = vqs[REQUEST_QUEUE];
    g_assert_cmpint(init_session(qts, dev, alloc, vq), ==, 0);
    qtest_memset(qts, addr, 1, 4096);
    for (int i = 0; i < G_N_ELEMENTS(sizes); i++) {
        uint32_t free_head, len, head = UINT32_MAX;

        if (sizes[i].out) {
            head = qvirtqueue_add(qts, vq, addr, sizes[i].out, false,
                                  sizes[i].in);
        }
        if (sizes[i].in) {
            free_head = qvirtqueue_add(qts, vq, addr + 2048, sizes[i].in, true,
                                       false);
            head = MIN(head, free_head);
        }
        qvirtqueue_kick(qts, dev, vq, head);
        qvirtio_wait_used_elem(qts, dev, vq, head, &len, TIMEOUT_US);
        g_assert_cmpint(len, ==, 0);
    }
    g_assert_cmpint(request(qts, dev, alloc, vq, FUSE_LOOKUP, "none", 5), ==,
                    -2);
    stop(dev, alloc, vqs);
}

static void test_hotplug(void *obj, void *data, QGuestAllocator *alloc)
{
    QVirtioFS *fs = obj;
    QTestState *qts = fs->pci_vdev.pdev->bus->qts;
    const char *arch = qtest_get_arch();
    g_autofree char *dir = g_dir_make_tmp("qtest-virtio-fs-XXXXXX", NULL);

    if (fs->pci_vdev.pdev->bus->not_hotpluggable) {
        g_test_skip("pci bus does not support hotplug");
    } else {
        qtest_qmp_device_add(qts, "virtio-fs-pci", "fs1",
                             "{'addr': '6', 'tag': 'two', 'path': %s}", dir);
        if (!strcmp(arch, "i386") || !strcmp(arch, "x86_64")) {
            qpci_unplug_acpi_device_test(qts, "fs1", 6);
        }
    }
    rmdir(dir);
}

static void remove_dir(void *path)
{
    rmdir(path);
    g_free(path);
}

static void *add_path(GString *cmd_line, void *arg)
{
    char *dir = g_dir_make_tmp("qtest-virtio-fs-XXXXXX", NULL);
    g_autofree char *props = NULL;
    const char *device;

    g_assert_nonnull(dir);
    device = strstr(cmd_line->str, " virtio-fs-pci");
    g_assert_nonnull(device);
    props = g_strdup_printf(",tag=share,path=%s", dir);
    g_string_insert(cmd_line,
                    device - cmd_line->str + strlen(" virtio-fs-pci"), props);
    g_test_queue_destroy(remove_dir, dir);
    return arg;
}

static void register_virtio_fs_test(void)
{
    QPCIAddress addr = { .devfn = QPCI_DEVFN(4, 0) };
    QOSGraphEdgeOptions edge_opts = { .extra_device_opts = "addr=04.0" };
    QOSGraphTestOptions opts = { .before = add_path };

    add_qpci_address(&edge_opts, &addr);
    qos_node_create_driver("virtio-fs-pci", virtio_fs_pci_create);
    qos_node_consumes("virtio-fs-pci", "pci-bus", &edge_opts);
    qos_node_produces("virtio-fs-pci", "virtio-fs");

    qos_add_test("requests", "virtio-fs", test_requests, &opts);
    qos_add_test("reset", "virtio-fs", test_reset, &opts);
    qos_add_test("queue-reset", "virtio-fs", test_queue_reset, &opts);
    qos_add_test("buffers", "virtio-fs", test_buffers, &opts);
    qos_add_test("hotplug", "virtio-fs", test_hotplug, &opts);
}

libqos_init(register_virtio_fs_test);
