/*
 * The I2S sound cell of the K2, the I/O chip of the Power Mac G5, and the
 * feature control registers of that chip, of which only the clocks and the
 * reset of this cell do something
 *
 * The samples go to a codec whose registers are on an I2C bus. There is no
 * recording: the guest gets silence at the speed of real sound.
 *
 * Based on the model by cat7, https://github.com/cat7/qemu, and on that of the
 * Screamer
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/audio/k2_i2s.h"
#include "hw/audio/tas3004.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "qemu/host-utils.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "system/dma.h"
#include "trace.h"

#define FCR1                    6       /* index in fcr[] */
#define   FCR1_CELL_ENABLE      0x00000400
#define   FCR1_RESET            0x00000800
#define   FCR1_CLOCK_ENABLE     0x00001000

#define REG_INT_CTL             0x00
#define   INT_PENDING           0x55550000      /* cleared by writing 1 */
#define   INT_CLOCKS_STOPPED    0x01000000
#define REG_SERIAL_FORMAT       0x10
#define REG_FRAME_COUNT         0x40
#define REG_WORD_SIZES          0x60

#define RING_SIZE               0x10000
#define RING_FRAMES(s)          (RING_SIZE >> (s)->shift)

/*
 * DMA takes the frames at the speed at which they are played, a few each
 * millisecond, plus what fits into the FIFO at the start. After a stall of the
 * host it catches up, but not on more than MAX_CREDIT_MS: that could be a
 * buffer that the guest has yet to fill again.
 */
#define TICK_NS                 (1 * SCALE_MS)
#define FIFO_FRAMES             128
#define MAX_CREDIT_MS           23

/* Bits 31 and 30 select a clock, which two dividers and 64 bits follow */
static uint32_t k2_i2s_rate(K2I2SState *s)
{
    static const uint32_t clocks[] = { 18432000, 45158400, 49152000 };
    uint32_t mclk = extract32(s->serial_format, 24, 5);
    uint32_t sclk = extract32(s->serial_format, 20, 4);
    uint32_t clock = s->serial_format >> 30;

    if (clock == ARRAY_SIZE(clocks)) {
        return 44100;
    }
    mclk = mclk == 0x14 ? 1 : mclk == 0x13 ? 3 : mclk == 0x12 ? 5 :
           (mclk + 1) * 2;
    sclk = sclk == 8 ? 1 : sclk == 9 ? 3 : (sclk + 1) * 2;
    /* What the dividers can give, but no codec can take */
    return MIN(MAX(clocks[clock] / (mclk * sclk * 64), 4000), 192000);
}

static void k2_i2s_audio_cb(void *opaque, int avail)
{
    K2I2SState *s = opaque;
    uint8_t buf[4096];
    uint32_t gain[2];

    tas3004_get_gain(s->codec, gain);

    while (s->fill && avail >= 1 << s->shift) {
        uint32_t n = MIN(MIN(avail, sizeof(buf)) >> s->shift,
                         MIN(s->fill, RING_FRAMES(s) - s->rpos));
        size_t written;

        memcpy(buf, s->ring + (s->rpos << s->shift), n << s->shift);
        for (int i = 0; i < n * 2; i++) {
            if (gain[i & 1] == 0x10000) {
                continue;
            }
            if (s->shift == 2) {
                int64_t v = (int16_t)lduw_be_p(buf + i * 2);

                v = (v * gain[i & 1]) >> 16;
                stw_be_p(buf + i * 2, MIN(MAX(v, INT16_MIN), INT16_MAX));
            } else {
                int64_t v = (int32_t)ldl_be_p(buf + i * 4);

                v = (v * gain[i & 1]) >> 16;
                stl_be_p(buf + i * 4, MIN(MAX(v, INT32_MIN), INT32_MAX));
            }
        }
        written = audio_be_write(s->audio_be, s->voice, buf, n << s->shift);
        written >>= s->shift;
        if (!written) {
            break;
        }
        s->rpos = (s->rpos + written) % RING_FRAMES(s);
        s->fill -= written;
        avail -= written << s->shift;
    }
}

/* Opening a voice is slow, so this is only for a new format */
static void k2_i2s_open_voice(K2I2SState *s)
{
    struct audsettings as = {
        .freq = s->rate,
        .nchannels = 2,
        .fmt = s->shift == 3 ? AUDIO_FORMAT_S32 : AUDIO_FORMAT_S16,
        .big_endian = true,
    };

    s->rpos = s->wpos = s->fill = 0;
    if (!s->audio_be) {
        return;
    }
    s->voice = audio_be_open_out(s->audio_be, s->voice, TYPE_K2_I2S, s,
                                 k2_i2s_audio_cb, &as);
    if (s->voice) {
        audio_be_set_active_out(s->audio_be, s->voice, true);
    } else {
        error_report("k2-i2s: could not open voice");
    }
}

static void k2_i2s_update_format(K2I2SState *s)
{
    uint32_t rate = k2_i2s_rate(s);
    /* 16 bits, or 24 bits in 32 */
    uint32_t shift = (s->word_sizes & 3) == 3 ? 3 : 2;

    if (rate != s->rate || shift != s->shift) {
        s->rate = rate;
        s->shift = shift;
        k2_i2s_open_voice(s);
    }
}

/* Transmission */

static void k2_i2s_update_credit(K2I2SState *s, uint32_t limit)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint64_t frames;

    if (now <= s->tx_last_ns) {
        s->tx_last_ns = now;
        return;
    }
    frames = muldiv64(now - s->tx_last_ns, s->rate, NANOSECONDS_PER_SECOND);
    s->tx_last_ns += muldiv64(frames, NANOSECONDS_PER_SECOND, s->rate);
    s->tx_credit = MIN(s->tx_credit + frames, limit);
}

static void k2_i2s_ring_write(K2I2SState *s, DBDMA_io *io, uint32_t frames)
{
    s->frame_count += frames;
    while (frames) {
        uint32_t n = MIN(frames, RING_FRAMES(s) - s->wpos);

        if (dma_memory_read(io->as, io->addr, s->ring + (s->wpos << s->shift),
                            n << s->shift, MEMTXATTRS_UNSPECIFIED)) {
            qemu_log_mask(LOG_GUEST_ERROR, "k2-i2s: cannot read samples at 0x%"
                          HWADDR_PRIx "\n", io->addr);
        }
        io->addr += n << s->shift;
        io->len -= n << s->shift;
        s->wpos = (s->wpos + n) % RING_FRAMES(s);
        s->fill += n;
        frames -= n;
    }
    if (s->fill > RING_FRAMES(s)) {
        /* The host does not keep up: drop the oldest ones */
        s->fill = RING_FRAMES(s);
        s->rpos = s->wpos;
    }
}

static void k2_i2s_tx_wait(K2I2SState *s)
{
    timer_mod(s->tx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + TICK_NS);
}

/*
 * dma_end() starts the next descriptor. That one waits for the timer again, so
 * they do not nest, and one without a frame takes a tick, so that a program
 * which loops on it does not keep the main loop busy.
 */
static void k2_i2s_tx_timer_cb(void *opaque)
{
    K2I2SState *s = opaque;
    DBDMA_io *io = s->tx_io;
    DBDMA_channel *ch = io->channel;
    uint32_t frames;

    k2_i2s_update_credit(s, s->rate * MAX_CREDIT_MS / 1000);
    frames = MIN(io->len >> s->shift, s->tx_credit);
    s->tx_credit -= frames;
    k2_i2s_ring_write(s, io, frames);

    if (io->len >> s->shift) {
        k2_i2s_tx_wait(s);
        return;
    }
    io->len = 0;
    io->dma_end(io);
    s->tx_idle = !(ch->regs[DBDMA_STATUS] & ACTIVE);
}

static void k2_i2s_tx(DBDMA_io *io)
{
    K2I2SState *s = io->opaque;

    k2_i2s_update_format(s);
    trace_k2_i2s_tx(io->addr, io->len, s->rate);
    /* While nothing was played, only the FIFO has become empty */
    k2_i2s_update_credit(s, s->tx_idle ? FIFO_FRAMES :
                                         s->rate * MAX_CREDIT_MS / 1000);
    s->tx_idle = false;
    if (s->tx_credit && io->len >> s->shift) {
        timer_mod(s->tx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    } else {
        k2_i2s_tx_wait(s);
    }
}

/* Is it the guest that stops the channel, and not just pauses or flushes it? */
static bool k2_i2s_dma_stopping(DBDMA_channel *ch)
{
    return ((ch->regs[DBDMA_CONTROL] >> 16) & RUN) &&
           !(ch->regs[DBDMA_CONTROL] & RUN);
}

static void k2_i2s_tx_flush(DBDMA_io *io)
{
    K2I2SState *s = io->opaque;

    if (k2_i2s_dma_stopping(io->channel)) {
        s->tx_credit = MIN(s->tx_credit, FIFO_FRAMES);
        s->tx_idle = true;
        timer_del(s->tx_timer);
        io->processing = false;
    }
}

/* Reception */

static void k2_i2s_rx_timer_cb(void *opaque)
{
    K2I2SState *s = opaque;
    DBDMA_io *io = s->rx_io;

    dma_memory_set(io->as, io->addr, 0, io->len, MEMTXATTRS_UNSPECIFIED);
    io->addr += io->len;
    io->len = 0;
    io->dma_end(io);
}

static void k2_i2s_rx(DBDMA_io *io)
{
    K2I2SState *s = io->opaque;
    uint32_t frames;

    k2_i2s_update_format(s);
    frames = io->len >> s->shift;
    timer_mod(s->rx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              (frames ? muldiv64(frames, NANOSECONDS_PER_SECOND, s->rate)
                      : TICK_NS));
}

static void k2_i2s_rx_flush(DBDMA_io *io)
{
    K2I2SState *s = io->opaque;

    if (k2_i2s_dma_stopping(io->channel)) {
        timer_del(s->rx_timer);
        io->processing = false;
    }
}

void k2_i2s_register_dma(K2I2SState *s, DBDMAState *dbdma, int tx, int rx)
{
    s->tx_io = &dbdma->channels[tx].io;
    s->rx_io = &dbdma->channels[rx].io;
    DBDMA_register_channel(dbdma, tx, s->dma_tx_irq, k2_i2s_tx,
                           k2_i2s_tx_flush, s);
    DBDMA_register_channel(dbdma, rx, s->dma_rx_irq, k2_i2s_rx,
                           k2_i2s_rx_flush, s);
}

/* Registers */

static uint64_t k2_fcr_read(void *opaque, hwaddr addr, unsigned size)
{
    return K2_I2S(opaque)->fcr[addr >> 2];
}

static void k2_fcr_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    K2I2SState *s = opaque;
    uint32_t on = FCR1_CELL_ENABLE | FCR1_CLOCK_ENABLE;

    trace_k2_fcr_write(addr, val);
    s->fcr[addr >> 2] = val;
    /* The guest waits for this before it changes the format */
    if ((s->fcr[FCR1] & (on | FCR1_RESET)) != on) {
        s->intr_ctl |= INT_CLOCKS_STOPPED;
    }
}

static const MemoryRegionOps k2_fcr_ops = {
    .read = k2_fcr_read,
    .write = k2_fcr_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static uint64_t k2_i2s_read(void *opaque, hwaddr addr, unsigned size)
{
    K2I2SState *s = opaque;
    uint32_t val = 0;

    switch (addr) {
    case REG_INT_CTL:
        val = s->intr_ctl;
        break;
    case REG_SERIAL_FORMAT:
        val = s->serial_format;
        break;
    case REG_FRAME_COUNT:
        val = s->frame_count;
        break;
    case REG_WORD_SIZES:
        val = s->word_sizes;
        break;
    }
    trace_k2_i2s_read(addr, val);
    return val;
}

static void k2_i2s_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    K2I2SState *s = opaque;

    trace_k2_i2s_write(addr, val);
    switch (addr) {
    case REG_INT_CTL:
        s->intr_ctl = (s->intr_ctl & INT_PENDING & ~val) |
                      (val & ~INT_PENDING);
        break;
    case REG_SERIAL_FORMAT:
        s->serial_format = val;
        break;
    case REG_FRAME_COUNT:
        s->frame_count = val;
        break;
    case REG_WORD_SIZES:
        s->word_sizes = val;
        break;
    }
}

static const MemoryRegionOps k2_i2s_ops = {
    .read = k2_i2s_read,
    .write = k2_i2s_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void k2_i2s_reset(DeviceState *dev)
{
    K2I2SState *s = K2_I2S(dev);

    memset(s->fcr, 0, sizeof(s->fcr));
    s->intr_ctl = INT_CLOCKS_STOPPED;
    s->serial_format = 0;
    s->word_sizes = 0;
    s->frame_count = 0;

    timer_del(s->tx_timer);
    timer_del(s->rx_timer);
    s->tx_last_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    s->tx_credit = 0;
    s->tx_idle = true;
    s->rpos = s->wpos = s->fill = 0;
}

static void k2_i2s_realize(DeviceState *dev, Error **errp)
{
    K2I2SState *s = K2_I2S(dev);
    Error *local_err = NULL;

    if (!s->codec) {
        error_setg(errp, "k2-i2s: no codec");
        return;
    }
    /* This is part of the board, so it is there without a backend, too */
    if (!audio_be_check(&s->audio_be, &local_err)) {
        warn_reportf_err(local_err, "k2-i2s: the guest's sound is off: ");
    }
    s->ring = g_malloc0(RING_SIZE);
    s->tx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, k2_i2s_tx_timer_cb, s);
    s->rx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, k2_i2s_rx_timer_cb, s);
    s->rate = 44100;
    s->shift = 2;
    k2_i2s_open_voice(s);
}

static void k2_i2s_init(Object *obj)
{
    K2I2SState *s = K2_I2S(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->fcr_mem, obj, &k2_fcr_ops, s, "k2-fcr",
                          sizeof(s->fcr));
    memory_region_init_io(&s->mem, obj, &k2_i2s_ops, s, "k2-i2s", 0x100);
    sysbus_init_mmio(sbd, &s->fcr_mem);
    sysbus_init_mmio(sbd, &s->mem);
    sysbus_init_irq(sbd, &s->dma_tx_irq);
    sysbus_init_irq(sbd, &s->dma_rx_irq);
}

static int k2_i2s_post_load(void *opaque, int version_id)
{
    K2I2SState *s = opaque;

    s->tx_credit = MIN(s->tx_credit, s->rate * MAX_CREDIT_MS / 1000);
    s->rate = 0;
    k2_i2s_update_format(s);
    return 0;
}

/* The descriptors in progress are in the state of the DBDMA controller */
static const VMStateDescription vmstate_k2_i2s = {
    .name = TYPE_K2_I2S,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = k2_i2s_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(fcr, K2I2SState, K2_NUM_FCRS),
        VMSTATE_UINT32(intr_ctl, K2I2SState),
        VMSTATE_UINT32(serial_format, K2I2SState),
        VMSTATE_UINT32(word_sizes, K2I2SState),
        VMSTATE_UINT32(frame_count, K2I2SState),
        VMSTATE_TIMER_PTR(tx_timer, K2I2SState),
        VMSTATE_TIMER_PTR(rx_timer, K2I2SState),
        VMSTATE_INT64(tx_last_ns, K2I2SState),
        VMSTATE_UINT32(tx_credit, K2I2SState),
        VMSTATE_BOOL(tx_idle, K2I2SState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property k2_i2s_properties[] = {
    DEFINE_AUDIO_PROPERTIES(K2I2SState, audio_be),
    DEFINE_PROP_LINK("codec", K2I2SState, codec, TYPE_I2C_SLAVE, I2CSlave *),
};

static void k2_i2s_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = k2_i2s_realize;
    dc->vmsd = &vmstate_k2_i2s;
    dc->user_creatable = false;
    device_class_set_legacy_reset(dc, k2_i2s_reset);
    device_class_set_props(dc, k2_i2s_properties);
    set_bit(DEVICE_CATEGORY_SOUND, dc->categories);
}

static const TypeInfo k2_i2s_types[] = {
    {
        .name = TYPE_K2_I2S,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(K2I2SState),
        .instance_init = k2_i2s_init,
        .class_init = k2_i2s_class_init,
    },
};

DEFINE_TYPES(k2_i2s_types)
