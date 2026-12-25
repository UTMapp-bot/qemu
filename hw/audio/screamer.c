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

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/audio.h"
#include "hw/core/hw-error.h"
#include "hw/core/irq.h"
#include "hw/audio/screamer.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "qemu/bswap.h"
#include "hw/ppc/mac_dbdma.h"
#include "system/system.h"
#include "qemu/cutils.h"
#include "qemu/log.h"
#include "qemu/typedefs.h"

/* debug screamer */
//#define DEBUG_SCREAMER

#ifdef DEBUG_SCREAMER
#define SCREAMER_DPRINTF(fmt, ...)                                  \
    do { printf("SCREAMER: " fmt , ## __VA_ARGS__); } while (0)
#else
#define SCREAMER_DPRINTF(fmt, ...)
#endif

/* chip registers */
#define SND_CTRL_REG   0x0
#define CODEC_CTRL_REG 0x1
#define CODEC_STAT_REG 0x2
#define CLIP_CNT_REG   0x3
#define BYTE_SWAP_REG  0x4
#define FRAME_CNT_REG  0x5

#define CODEC_CTRL_MASKECMD        (0x1 << 24)
#define CODEC_CTRL1_RECALIBRATE    0x4

#define CODEC_STAT_MANUFACTURER_CRYSTAL    0x100
#define CODEC_STAT_AWACS_REVISION          0x3000
#define CODEC_STAT_MASK_VALID              (0x1 << 22) 

/* Audio */
static const char *s_spk = "screamer";

/*
 * The real chip pulls TX samples from DBDMA at the codec sample rate through
 * a small FIFO, so OUTPUT descriptors complete in real time. Emulate that:
 * TX DMA may consume s->rate frames per second of virtual time, plus up to
 * SCREAMER_FIFO_FRAMES of lead. Without this a guest ring that fits in our
 * buffer completes (and raises its interrupts) almost instantly, which is
 * what the Mac OS 9 driver does with VM off (>= 1 GB RAM): one 4 KiB page.
 */
#define SCREAMER_FIFO_FRAMES 128
#define SCREAMER_TICK_NS     (1 * SCALE_MS)
/*
 * A late tick catches up on the frames that are due already: what is dropped
 * here is dropped for good, and the guest's sound plays slow. The bound is the
 * smallest ring that a guest is known to use, the one of Mac OS 9, so a long
 * stall cannot send a ring twice before the guest refills it.
 *
 * One tick sends half of that at most, as the Mac OS 9 driver starts over if
 * both halves of its ring complete at once.
 */
#define SCREAMER_TX_MAX_CREDIT 1024
#define SCREAMER_TX_MAX_BURST  (SCREAMER_TX_MAX_CREDIT / 2)

/* Accrue TX credit for the virtual time elapsed, up to @limit frames */
static void screamer_tx_credit_update(ScreamerState *s, uint32_t limit)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint64_t frames;

    if (now <= s->tx_last_ns) {
        /* The virtual clock went back (loadvm): restart the accounting */
        s->tx_last_ns = now;
        return;
    }
    frames = muldiv64(now - s->tx_last_ns, s->rate, NANOSECONDS_PER_SECOND);
    s->tx_last_ns += muldiv64(frames, NANOSECONDS_PER_SECOND, s->rate);
    if (s->tx_credit < limit) {
        s->tx_credit = MIN(s->tx_credit + frames, limit);
    }
}

/* The samples in guest memory are little-endian if this is set */
#define BYTE_SWAP_LE   0x1

static void screamer_swap_samples(uint8_t *buf, size_t len)
{
    size_t i;

    for (i = 0; i < len; i += 2) {
        stw_be_p(buf + i, lduw_le_p(buf + i));
    }
}

/* Copy guest frames into the ring; drop the oldest if the host lags */
static void screamer_ring_write(ScreamerState *s, hwaddr addr, uint32_t frames)
{
    bool swap = s->has_byte_swap && (s->regs[BYTE_SWAP_REG] & BYTE_SWAP_LE);

    while (frames) {
        uint32_t n = MIN(frames, s->samples - s->wpos);
        MemTxResult res;

        res = dma_memory_read(&address_space_memory, addr,
                              &s->mixbuf[s->wpos << s->shift], n << s->shift,
                              MEMTXATTRS_UNSPECIFIED);
        if (res != MEMTX_OK) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "screamer: TX DMA read failed at 0x%" HWADDR_PRIx
                          "\n", addr);
        }
        if (swap) {
            screamer_swap_samples(&s->mixbuf[s->wpos << s->shift],
                                  n << s->shift);
        }
        s->wpos = (s->wpos + n) % s->samples;
        s->fill += n;
        addr += n << s->shift;
        frames -= n;
    }

    if (s->fill > s->samples) {
        SCREAMER_DPRINTF("TX ring overrun, dropped %d frames\n",
                         s->fill - s->samples);
        s->rpos = s->wpos;
        s->fill = s->samples;
    }
}

/* Write back res_count and xfer_status of the current command */
static void screamer_dma_update_status(DBDMA_channel *ch, uint32_t len)
{
    dbdma_cmd *current = &ch->current;

    current->xfer_status = cpu_to_le16(ch->regs[DBDMA_STATUS]);
    current->res_count = cpu_to_le16(len);

    dma_memory_write(&address_space_memory,
                     ch->regs[DBDMA_CMDPTR_LO] +
                     offsetof(dbdma_cmd, res_count),
                     &current->res_count,
                     sizeof(current->res_count) +
                     sizeof(current->xfer_status),
                     MEMTXATTRS_UNSPECIFIED);
}

/*
 * On a flush, tell the guest how much an INPUT command has received. Only a
 * command in progress has anything to report: after it, @ch->current is
 * already the next one, or a stale copy if the guest moved the pointer.
 */
static void screamer_dma_flush_status(DBDMA_channel *ch)
{
    uint16_t cmd = le16_to_cpu(ch->current.command) & COMMAND_MASK;

    if (ch->io.processing && (cmd == INPUT_MORE || cmd == INPUT_LAST)) {
        screamer_dma_update_status(ch, ch->io.len);
    }
}

/* Is the flush caused by the guest clearing RUN? */
static bool screamer_dma_stopping(DBDMA_channel *ch)
{
    return ((ch->regs[DBDMA_CONTROL] >> 16) & RUN) &&
           !(ch->regs[DBDMA_CONTROL] & RUN);
}

static void screamer_tx_wait(ScreamerState *s)
{
    s->tx_burst = 0;
    timer_mod(s->tx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                           SCREAMER_TICK_NS);
}

/*
 * Move the frames that are due. TX DMA only ever runs from this timer:
 * dma_end() makes DBDMA start the next descriptor at once, so completing
 * one from the callback that starts it would nest them.
 */
static void screamer_tx_timer_cb(void *opaque)
{
    ScreamerState *s = opaque;
    DBDMA_io *io = s->io;
    DBDMA_channel *ch = io->channel;
    uint32_t frames;

    screamer_tx_credit_update(s, SCREAMER_TX_MAX_CREDIT);
    frames = MIN(io->len >> s->shift, s->tx_credit);
    frames = MIN(frames, SCREAMER_TX_MAX_BURST - s->tx_burst);

    if (frames) {
        screamer_ring_write(s, io->addr, frames);
        io->addr += frames << s->shift;
        io->len -= frames << s->shift;
        s->tx_credit -= frames;
        s->tx_burst += frames;

        /* The frame counter counts frames sent to the codec */
        s->regs[FRAME_CNT_REG] += frames;
        SCREAMER_DPRINTF("DMA actually transferred 0x%x\n",
                         frames << s->shift);
    }

    /* A trailing partial frame can never be consumed; drop it */
    if (io->len < (1 << s->shift)) {
        io->len = 0;
    }

    /* Continue DBDMA if we have completed the transfer, otherwise defer */
    if (io->len == 0) {
        SCREAMER_DPRINTF("-> End of transfer\n");
        io->dma_end(io);
        /* A program that is at a NOP, say, will go on from a bottom half */
        s->tx_idle = !(ch->regs[DBDMA_STATUS] & ACTIVE);
    } else {
        screamer_tx_wait(s);
    }
}

static void pmac_screamer_tx(DBDMA_io *io)
{
    ScreamerState *s = io->opaque;
    bool empty = !(io->len >> s->shift);

    SCREAMER_DPRINTF("DMA TX transfer: addr %" HWADDR_PRIx
                     " len: %x\n", io->addr, io->len);

    /* Time the channel spent idle only fills the FIFO */
    screamer_tx_credit_update(s, s->tx_idle ? SCREAMER_FIFO_FRAMES
                                            : SCREAMER_TX_MAX_CREDIT);
    s->tx_idle = false;
    if (empty || s->tx_burst == SCREAMER_TX_MAX_BURST) {
        /* An empty descriptor takes a tick, as a program can loop on one */
        screamer_tx_wait(s);
    } else {
        timer_mod(s->tx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    }
}

static void pmac_screamer_tx_flush(DBDMA_io *io)
{
    ScreamerState *s = io->opaque;
    DBDMA_channel *ch = io->channel;

    SCREAMER_DPRINTF("DMA TX flush!\n");
    screamer_dma_flush_status(ch);

    /*
     * The guest is stopping the channel: abandon any deferred transfer.
     * Otherwise (PAUSE, FLUSH) let it finish: it completes through
     * dma_end, and clearing processing now would make DBDMA restart the
     * same descriptor and send its frames twice.
     */
    if (screamer_dma_stopping(ch)) {
        s->tx_credit = MIN(s->tx_credit, SCREAMER_FIFO_FRAMES);
        s->tx_idle = true;
        timer_del(s->tx_timer);
        ch->io.processing = false;
    }
}

/*
 * There is no capture source: RX DMA receives silence. Like real hardware,
 * an INPUT descriptor completes only after its frames have been sampled,
 * i.e. after len / frame size / rate seconds.
 */
static void screamer_rx_timer_cb(void *opaque)
{
    ScreamerState *s = opaque;
    DBDMA_io *io = s->rx_io;

    /*
     * Only armed for a live transfer (flush and reset delete it); a
     * zero-length INPUT still has to complete.
     */
    if (dma_memory_set(&address_space_memory, io->addr, 0, io->len,
                       MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "screamer: RX DMA write failed at 0x%" HWADDR_PRIx
                      "\n", io->addr);
    }
    io->addr += io->len;
    io->len = 0;
    io->dma_end(io);
}

static void pmac_screamer_rx(DBDMA_io *io)
{
    ScreamerState *s = io->opaque;
    uint64_t frames = io->len >> s->shift;
    int64_t delay = frames ? muldiv64(frames, NANOSECONDS_PER_SECOND, s->rate)
                           : SCREAMER_TICK_NS;

    SCREAMER_DPRINTF("DMA RX transfer: addr %" HWADDR_PRIx
                     " len: %x\n", io->addr, io->len);

    timer_mod(s->rx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + delay);
}

static void pmac_screamer_rx_flush(DBDMA_io *io)
{
    ScreamerState *s = io->opaque;
    DBDMA_channel *ch = io->channel;

    SCREAMER_DPRINTF("DMA RX flush!\n");
    screamer_dma_flush_status(ch);

    /* The guest is stopping the channel: abandon the pending transfer */
    if (screamer_dma_stopping(ch)) {
        timer_del(s->rx_timer);
        ch->io.processing = false;
    }
}

void macio_screamer_register_dma(ScreamerState *s, DBDMAState *dbdma,
                                 int txchannel, int rxchannel)
{
    /*
     * Transfers in progress are tracked in the channels, which migrate
     * with the DBDMA controller.
     */
    s->io = &dbdma->channels[txchannel].io;
    s->rx_io = &dbdma->channels[rxchannel].io;
    DBDMA_register_channel(dbdma, txchannel, s->dma_tx_irq,
                           pmac_screamer_tx, pmac_screamer_tx_flush, s);
    DBDMA_register_channel(dbdma, rxchannel, s->dma_rx_irq,
                           pmac_screamer_rx, pmac_screamer_rx_flush, s);
}

static void screamerspk_callback(void *opaque, int free_b)
{
    ScreamerState *s = opaque;

    while (s->fill && free_b >= (1 << s->shift)) {
        uint32_t n = MIN(MIN(free_b >> s->shift, s->fill),
                         s->samples - s->rpos);
        size_t written;

        written = audio_be_write(s->audio_be, s->voice,
                                 &s->mixbuf[s->rpos << s->shift],
                                 n << s->shift) >> s->shift;
        SCREAMER_DPRINTF("  - generated %zu, fill %d, rpos %d\n", written,
                         s->fill, s->rpos);
        if (!written) {
            break;
        }
        s->rpos = (s->rpos + written) % s->samples;
        s->fill -= written;
        free_b -= written << s->shift;
    }
}

static void screamer_update_volume(ScreamerState *s)
{
    uint8_t muted = s->codec_ctrl_regs[0x1] & 0x80 ? 1 : 0;
    uint8_t att_left = (s->codec_ctrl_regs[0x4] & 0x3c0) >> 6;
    uint8_t att_right = (s->codec_ctrl_regs[0x4] & 0xf);

    SCREAMER_DPRINTF("setting mute: %d, attenuation L: %d R: %d\n",
                     muted, att_left, att_right);

    if (!s->voice) {
        return;
    }

    audio_be_set_volume_out_lr(s->audio_be, s->voice, muted,
                               (0xf - att_left) << 4, (0xf - att_right) << 4);
}

static void screamer_update_settings(ScreamerState *s)
{
    struct audsettings as = {
        .freq = s->rate,
        .nchannels = 2,
        .fmt = AUDIO_FORMAT_S16,
        .big_endian = true,
    };

    if (!s->audio_be) {
        return;
    }

    s->voice = audio_be_open_out(s->audio_be, s->voice, s_spk, s,
                                 screamerspk_callback, &as);
    if (!s->voice) {
        error_report("%s: could not open voice", s_spk);
        return;
    }

    /* A voice that was opened anew starts at full volume */
    screamer_update_volume(s);
    audio_be_set_active_out(s->audio_be, s->voice, true);
}

static void screamer_reset(DeviceState *dev)
{
    ScreamerState *s = SCREAMER(dev);

    memset(s->regs, 0, sizeof(s->regs));
    memset(s->codec_ctrl_regs, 0, sizeof(s->codec_ctrl_regs));

    s->rate = 44100;
    screamer_update_settings(s);

    timer_del(s->tx_timer);
    timer_del(s->rx_timer);
    s->tx_last_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    s->tx_credit = 0;
    s->tx_burst = 0;
    s->tx_idle = true;
    s->wpos = 0;
    s->rpos = 0;
    s->fill = 0;

    return;
}

static void screamer_realizefn(DeviceState *dev, Error **errp)
{
    ScreamerState *s = SCREAMER(dev);
    Error *local_err = NULL;

    /*
     * The device is part of the board, so a machine without an audio
     * backend has it too: the guest can play, and nobody hears it.
     */
    if (!audio_be_check(&s->audio_be, &local_err)) {
        warn_reportf_err(local_err, "screamer: the guest's sound is off: ");
    }

    s->shift = 2;
    s->samples = SCREAMER_BUFFER_SIZE >> s->shift;
    s->mixbuf = g_malloc0(SCREAMER_BUFFER_SIZE);
    s->tx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, screamer_tx_timer_cb, s);
    s->rx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, screamer_rx_timer_cb, s);

    s->rate = 44100;
    screamer_update_settings(s);
}

/* Basic rate selection */
static void screamer_update_rate(ScreamerState *s)
{
    switch ((s->regs[SND_CTRL_REG] & 0x700) >> 8) {
    case 0x00:
        s->rate = 44100;
        break;
    case 0x1:
        s->rate = 29400;
        break;
    case 0x2:
        s->rate = 22050;
        break;
    case 0x3:
        s->rate = 17640;
        break;
    case 0x4:
        s->rate = 14700;
        break;
    case 0x5:
        s->rate = 11025;
        break;
    case 0x6:
        s->rate = 8820;
        break;
    case 0x7:
        s->rate = 7350;
        break;
    }

    SCREAMER_DPRINTF("basic rate: %d\n", s->rate);
    screamer_update_settings(s);
}

static void screamer_control_write(ScreamerState *s, uint32_t val)
{
    SCREAMER_DPRINTF("%s: val %" PRId32 "\n", __func__, val);

    s->regs[SND_CTRL_REG] = val;
    screamer_update_rate(s);
}

static void screamer_codec_write(ScreamerState *s, hwaddr addr, uint64_t val)
{
    if (addr == 0x1) {
        /* Clear recalibrate if set */
        val &= ~CODEC_CTRL1_RECALIBRATE;
    }

    s->codec_ctrl_regs[addr] = val;

    /* Mute and speaker attenuation */
    if (addr == 0x1 || addr == 0x4) {
        screamer_update_volume(s);
    }
}

static uint64_t screamer_read(void *opaque, hwaddr addr, unsigned size)
{
    ScreamerState *s = opaque;
    uint32_t val;

    addr = addr >> 4;
    switch (addr) {
    case SND_CTRL_REG:
        val = s->regs[addr];
        break;
    case CODEC_CTRL_REG:
        val = s->regs[addr] & ~CODEC_CTRL_MASKECMD;
        break;
    case CODEC_STAT_REG:
        if (s->codec_ctrl_regs[7] & 1) {
            /* Read back mode */
            val = s->codec_ctrl_regs[(s->codec_ctrl_regs[7] >> 1) & 0x7];
        } else {
            /* Return status register */
            val = s->regs[addr] & ~0xff00;
            val |= CODEC_STAT_MANUFACTURER_CRYSTAL | CODEC_STAT_AWACS_REVISION |
                   CODEC_STAT_MASK_VALID;
        }
        break;
    case CLIP_CNT_REG:
    case BYTE_SWAP_REG:
    case FRAME_CNT_REG:
        val = s->regs[addr];
        break;
    default:
        qemu_log_mask(LOG_UNIMP,
                  "screamer: Unimplemented register read "
                  "reg 0x%" HWADDR_PRIx " size 0x%x\n",
                  addr, size);
        val = 0;
        break;
    }

    SCREAMER_DPRINTF("%s: addr " HWADDR_FMT_plx " -> %x\n", __func__, addr, val);

    return val;
}

static void screamer_write(void *opaque, hwaddr addr,
                           uint64_t val, unsigned size)
{
    ScreamerState *s = opaque;
    uint32_t codec_addr;

    addr = addr >> 4;

    SCREAMER_DPRINTF("%s: addr " HWADDR_FMT_plx " val %" PRIx64 "\n", __func__, addr, val);

    switch (addr) {
    case SND_CTRL_REG:
        screamer_control_write(s, val & 0xffffffff);
        break;
    case CODEC_CTRL_REG:
        s->regs[addr] = val & 0xffffffff;
        codec_addr = (val & 0x7fff) >> 12;
        screamer_codec_write(s, codec_addr, val & 0xfff);
        break;
    case CODEC_STAT_REG:
    case CLIP_CNT_REG:
    case BYTE_SWAP_REG:
    case FRAME_CNT_REG:
        s->regs[addr] = val & 0xffffffff;
        break;
    default:
        qemu_log_mask(LOG_UNIMP,
                  "screamer: Unimplemented register write "
                  "reg 0x%" HWADDR_PRIx " size 0x%x value 0x%" PRIx64 "\n",
                  addr, size, val);
        break;
    }

    return;
}

static const MemoryRegionOps screamer_ops = {
    .read = screamer_read,
    .write = screamer_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    }
};

static void screamer_initfn(Object *obj)
{
    SysBusDevice *d = SYS_BUS_DEVICE(obj);
    ScreamerState *s = SCREAMER(obj);

    memory_region_init_io(&s->mem, obj, &screamer_ops, s, "screamer", 0x1000);
    sysbus_init_mmio(d, &s->mem);
    sysbus_init_irq(d, &s->irq);
    sysbus_init_irq(d, &s->dma_tx_irq);
    sysbus_init_irq(d, &s->dma_rx_irq);
}

static int screamer_post_load(void *opaque, int version_id)
{
    ScreamerState *s = opaque;

    s->tx_credit = MIN(s->tx_credit, SCREAMER_TX_MAX_CREDIT);
    s->wpos = 0;
    s->rpos = 0;
    s->fill = 0;
    /* Opens the voice with the guest's rate and volume */
    screamer_update_rate(s);
    return 0;
}

/*
 * The descriptors in progress are part of the DBDMA channels' state. What
 * is in the ring has been consumed as far as the guest can tell; those few
 * milliseconds are not worth sending.
 */
static const VMStateDescription vmstate_screamer = {
    .name = "screamer",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = screamer_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, ScreamerState, SCREAMER_NUM_REGS),
        VMSTATE_UINT32_ARRAY(codec_ctrl_regs, ScreamerState,
                             SCREAMER_NUM_CODEC_REGS),
        VMSTATE_TIMER_PTR(tx_timer, ScreamerState),
        VMSTATE_INT64(tx_last_ns, ScreamerState),
        VMSTATE_UINT32(tx_credit, ScreamerState),
        VMSTATE_BOOL(tx_idle, ScreamerState),
        VMSTATE_TIMER_PTR(rx_timer, ScreamerState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property screamer_properties[] = {
    DEFINE_AUDIO_PROPERTIES(ScreamerState, audio_be),
    DEFINE_PROP_BOOL("byte-swap", ScreamerState, has_byte_swap, false),
};

static void screamer_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = screamer_realizefn;
    device_class_set_legacy_reset(dc, screamer_reset);
    dc->vmsd = &vmstate_screamer;
    device_class_set_props(dc, screamer_properties);
}

static const TypeInfo screamer_type_info = {
    .name = TYPE_SCREAMER,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ScreamerState),
    .instance_init = screamer_initfn,
    .class_init = screamer_class_init,
};

static void screamer_register_types(void)
{
    type_register_static(&screamer_type_info);
}

type_init(screamer_register_types)
