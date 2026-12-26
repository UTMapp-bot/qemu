/*
 * The I2S sound cell of the K2, the I/O chip of the Power Mac G5
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_AUDIO_K2_I2S_H
#define HW_AUDIO_K2_I2S_H

#include "hw/core/sysbus.h"
#include "hw/i2c/i2c.h"
#include "hw/ppc/mac_dbdma.h"
#include "qemu/audio.h"
#include "qom/object.h"

#define TYPE_K2_I2S "k2-i2s"
OBJECT_DECLARE_SIMPLE_TYPE(K2I2SState, K2_I2S)

/* FCR10 to FCR6 and then FCR0 to FCR5 */
#define K2_NUM_FCRS             11

struct K2I2SState {
    SysBusDevice parent_obj;

    MemoryRegion fcr_mem;
    MemoryRegion mem;
    qemu_irq dma_tx_irq;
    qemu_irq dma_rx_irq;

    uint32_t fcr[K2_NUM_FCRS];
    uint32_t intr_ctl;
    uint32_t serial_format;
    uint32_t word_sizes;
    uint32_t frame_count;

    AudioBackend *audio_be;
    I2CSlave *codec;
    SWVoiceOut *voice;
    uint32_t rate;              /* these two are what the voice is open for */
    uint32_t shift;             /* of the size of a frame */

    uint8_t *ring;              /* frames that wait for the host */
    uint32_t rpos, wpos, fill;  /* in frames */

    DBDMA_io *tx_io, *rx_io;    /* valid while the timer is armed */
    QEMUTimer *tx_timer, *rx_timer;
    int64_t tx_last_ns;         /* when the credit was up to date */
    uint32_t tx_credit;         /* frames that DMA may take now */
    bool tx_idle;               /* no program is running */
};

void k2_i2s_register_dma(K2I2SState *s, DBDMAState *dbdma, int tx, int rx);

#endif
