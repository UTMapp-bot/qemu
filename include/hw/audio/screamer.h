/*
 * QEMU PowerMac Awacs Screamer device support
 *
 * Copyright (c) 2016 Mark Cave-Ayland
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#ifndef HW_AUDIO_SCREAMER_H
#define HW_AUDIO_SCREAMER_H

#include "hw/core/sysbus.h"
#include "hw/ppc/mac_dbdma.h"
#include "qemu/audio.h"

#define TYPE_SCREAMER "screamer"
OBJECT_DECLARE_SIMPLE_TYPE(ScreamerState, SCREAMER)

#define SCREAMER_BUFFER_SIZE 0x4000
#define SCREAMER_NUM_REGS 6
#define SCREAMER_NUM_CODEC_REGS 8

struct ScreamerState {
    /*< private >*/
    SysBusDevice parent_obj;

    /*< public >*/
    MemoryRegion mem;
    qemu_irq irq;
    qemu_irq dma_tx_irq;
    qemu_irq dma_rx_irq;

    /*
     * Whether BYTE_SWAP_REG works. It does in the I/O chips of Old World
     * Macs. KeyLargo has the register, but the samples stay big-endian.
     */
    bool has_byte_swap;

    AudioBackend *audio_be;
    SWVoiceOut *voice;
    uint8_t *mixbuf;        /* ring of TX frames waiting for the host */
    int samples;            /* ring size in frames */
    int shift;

    uint32_t wpos;          /* ring write index (frames) */
    uint32_t rpos;          /* ring read index (frames) */
    uint32_t fill;          /* frames in the ring */

    QEMUTimer *tx_timer;    /* paces TX DMA at the sample rate */
    int64_t tx_last_ns;
    uint32_t tx_credit;     /* frames TX DMA may consume now */
    uint32_t tx_burst;      /* frames it has consumed since the last tick */
    bool tx_idle;           /* the channel program is not running */

    uint32_t rate;
    DBDMA_io *io;           /* TX transfer, valid while tx_timer is armed */

    QEMUTimer *rx_timer;    /* completes RX DMA at the sample rate */
    DBDMA_io *rx_io;        /* RX transfer, valid while rx_timer is armed */

    uint32_t regs[SCREAMER_NUM_REGS];
    uint32_t codec_ctrl_regs[SCREAMER_NUM_CODEC_REGS];
};

void macio_screamer_register_dma(ScreamerState *s, DBDMAState *dbdma,
                                 int txchannel, int rxchannel);

#endif
