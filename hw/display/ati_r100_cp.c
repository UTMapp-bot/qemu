/*
 * QEMU ATI Radeon R100 emulation: memory controller and command processor
 *
 * Copyright (c) 2026 RetroBoot contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The registers and packets are those of AMD's documentation for the R100 and
 * of the radeon drivers of Linux and X.org. The microcode that a guest loads
 * can be read back but does not run, the packets are interpreted here.
 *
 * A guest can queue any amount of work with a single register write. This runs
 * for a limited time in the vCPU thread and continues from a timer.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "hw/core/cpu.h"
#include "ati_r100.h"
#include "ati_regs.h"
#include "trace.h"

/* How long to run packets at a time, in the vCPU and in the main loop */
#define CP_VCPU_TIME_NS     (50 * SCALE_MS)
#define CP_TIMER_TIME_NS    (5 * SCALE_MS)
#define CP_TIMER_PAUSE_NS   (1 * SCALE_MS)

#define CP_IB_MAX_DWORDS    0x100000

/*
 * The engines use addresses of the memory controller. MC_FB_LOCATION maps the
 * VRAM and MC_AGP_LOCATION the AGP aperture. A PCI card has a GART, which maps
 * pages with a table in system memory. Any other address is one on the bus.
 */
static bool in_vram_window(ATIVGAState *s, uint32_t addr, uint32_t *start,
                           uint32_t *end)
{
    uint32_t location = s->r100->regs[MC_FB_LOCATION / 4];

    /* All of the VRAM is at 0 until the guest changes that */
    *start = location << 16;
    *end = location ? location | 0xffff : s->vga.vram_size - 1;
    return *start < *end && addr >= *start && addr <= *end;
}

static bool in_gart_window(ATIVGAState *s, uint32_t addr, uint32_t *start)
{
    const uint32_t *regs = s->r100->regs;

    *start = regs[PCIGART_LO_ADDR / 4];
    return (regs[PCIGART_CNTL / 4] & 1) && addr >= *start &&
           addr <= regs[PCIGART_HI_ADDR / 4];
}

static bool in_agp_window(ATIVGAState *s, uint32_t addr, uint32_t *start,
                          uint32_t *end)
{
    uint32_t location = s->r100->regs[MC_AGP_LOCATION / 4];

    *start = location << 16;
    *end = location | 0xffff;
    return location && *start < *end && addr >= *start && addr <= *end;
}

ATIMemType ati_mem_translate(ATIVGAState *s, uint32_t addr, uint64_t *offset,
                             uint64_t *len)
{
    const uint32_t *regs = s->r100->regs;
    uint32_t start, end;

    if (in_vram_window(s, addr, &start, &end)) {
        *offset = addr - start;
        if (*offset >= s->vga.vram_size) {
            *len = (uint64_t)end + 1 - addr;
            return ATI_MEM_NONE;
        }
        *len = MIN(s->vga.vram_size - *offset, (uint64_t)end + 1 - addr);
        return ATI_MEM_VRAM;
    }
    if (in_gart_window(s, addr, &start)) {
        uint32_t page = (addr - start) / 4096;
        uint32_t entry = 0;

        pci_dma_read(&s->dev, regs[PCIGART_PT_BASE / 4] + page * 4ULL,
                     &entry, sizeof(entry));
        *offset = (le32_to_cpu(entry) & ~0xfffU) | (addr & 0xfff);
        *len = 0x1000 - (addr & 0xfff);
        return ATI_MEM_BUS;
    }
    if (in_agp_window(s, addr, &start, &end)) {
        *offset = regs[AGP_BASE / 4] + (uint64_t)(addr - start);
        *len = (uint64_t)end + 1 - addr;
        return ATI_MEM_BUS;
    }
    *offset = addr;
    *len = 4 * GiB - addr;
    return ATI_MEM_BUS;
}

/*
 * The driver of Mac OS 9 gives the 2D engine offsets into the VRAM. Make them
 * an address. Drivers do not use bus addresses for it.
 */
uint32_t ati_mem_2d_addr(ATIVGAState *s, uint32_t addr)
{
    uint32_t start, end;

    if (in_gart_window(s, addr, &start) ||
        in_agp_window(s, addr, &start, &end) ||
        in_vram_window(s, addr, &start, &end)) {
        return addr;
    }
    return start + addr;
}

/* Is all of this in the VRAM, and where? */
bool ati_mem_vram(ATIVGAState *s, uint32_t addr, uint64_t len,
                  uint64_t *offset)
{
    uint64_t contiguous;

    return ati_mem_translate(s, addr, offset, &contiguous) == ATI_MEM_VRAM &&
           len <= contiguous;
}

/* What cannot be read is zero */
void ati_mem_read(ATIVGAState *s, uint32_t addr, void *buf, uint64_t len)
{
    uint8_t *p = buf;

    while (len) {
        uint64_t offset, n;
        ATIMemType type = ati_mem_translate(s, addr, &offset, &n);

        n = MIN(n, len);
        if (type == ATI_MEM_VRAM) {
            memcpy(p, s->vga.vram_ptr + offset, n);
        } else if (type != ATI_MEM_BUS ||
                   pci_dma_read(&s->dev, offset, p, n) != MEMTX_OK) {
            qemu_log_mask(LOG_GUEST_ERROR, "ati: cannot read 0x%x\n", addr);
            memset(p, 0, n);
        }
        p += n;
        addr += n;
        len -= n;
    }
}

void ati_mem_write(ATIVGAState *s, uint32_t addr, const void *buf,
                   uint64_t len)
{
    const uint8_t *p = buf;

    while (len) {
        uint64_t offset, n;
        ATIMemType type = ati_mem_translate(s, addr, &offset, &n);

        n = MIN(n, len);
        if (type == ATI_MEM_VRAM) {
            memcpy(s->vga.vram_ptr + offset, p, n);
            memory_region_set_dirty(&s->vga.vram, offset, n);
        } else if (type != ATI_MEM_BUS ||
                   pci_dma_write(&s->dev, offset, p, n) != MEMTX_OK) {
            qemu_log_mask(LOG_GUEST_ERROR, "ati: cannot write 0x%x\n", addr);
        }
        p += n;
        addr += n;
        len -= n;
    }
}

static unsigned int cp_packet_dwords(uint32_t header)
{
    switch (header >> 30) {
    case 1:
        return 3;
    case 2:
        return 1;
    default:
        return ((header >> 16) & 0x3fff) + 2;
    }
}

static unsigned int cp_ring_dwords(ATIVGAState *s)
{
    return 2U << MIN(s->r100->regs[CP_RB_CNTL / 4] & 0x3f, 21);
}

static uint32_t cp_ring_wptr(ATIVGAState *s)
{
    return s->r100->regs[CP_RB_WPTR / 4] & (cp_ring_dwords(s) - 1);
}

/* The buffers use the byte order that is set for the ring */
static void cp_read_dwords(ATIVGAState *s, uint32_t addr, uint32_t *buf,
                           unsigned int n)
{
    unsigned int mode = s->r100->regs[CP_RB_CNTL / 4] >> 16;

    ati_mem_read(s, addr, buf, n * 4ULL);
    for (unsigned int i = 0; i < n; i++) {
        buf[i] = ati_swap32(le32_to_cpu(buf[i]), mode);
    }
}

static bool cp_load_from_ib(ATIVGAState *s)
{
    ATICPState *cp = &s->r100->cp;
    unsigned int n;

    cp_read_dwords(s, cp->ib_addr, cp->packet, 1);
    n = cp_packet_dwords(cp->packet[0]);
    if (n > cp->ib_len) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "ati: indirect buffer ends inside a packet\n");
        cp->ib_len = 0;
        return false;
    }
    cp_read_dwords(s, cp->ib_addr + 4, cp->packet + 1, n - 1);
    cp->ib_addr += n * 4;
    cp->ib_len -= n;
    cp->packet_len = n;
    return true;
}

static bool cp_load_from_ring(ATIVGAState *s)
{
    ATICPState *cp = &s->r100->cp;
    unsigned int size = cp_ring_dwords(s);
    uint32_t base = s->r100->regs[CP_RB_BASE / 4];
    uint32_t rptr = cp->rptr & (size - 1);
    unsigned int avail = (cp_ring_wptr(s) - rptr) & (size - 1);
    unsigned int n, first;

    if (!avail) {
        return false;
    }
    cp_read_dwords(s, base + rptr * 4, cp->packet, 1);
    n = cp_packet_dwords(cp->packet[0]);
    if (n > avail) {
        return false;
    }
    first = MIN(n, size - rptr);
    cp_read_dwords(s, base + rptr * 4, cp->packet, first);
    cp_read_dwords(s, base, cp->packet + first, n - first);
    cp->rptr = (rptr + n) & (size - 1);
    cp->packet_len = n;
    return true;
}

static bool cp_load_from_queue(ATIVGAState *s, ATICPQueue *q)
{
    ATICPState *cp = &s->r100->cp;
    unsigned int n;

    if (!q->len) {
        return false;
    }
    n = cp_packet_dwords(q->buf[0]);
    if (n > q->len) {
        return false;
    }
    memcpy(cp->packet, q->buf, n * 4);
    q->len -= n;
    memmove(q->buf, q->buf + n, q->len * 4);
    cp->packet_len = n;
    return true;
}

/* An indirect buffer runs to its end before anything that comes after it */
static bool cp_load_packet(ATIVGAState *s)
{
    ATICPState *cp = &s->r100->cp;

    cp->packet_pos = 1;
    while (cp->ib_len) {
        if (cp_load_from_ib(s)) {
            return true;
        }
    }
    return cp_load_from_ring(s) ||
           cp_load_from_queue(s, &cp->pio[0]) ||
           cp_load_from_queue(s, &cp->pio[1]);
}

/* Returns false if the time is over before the packet is finished */
static bool cp_execute(ATIVGAState *s)
{
    ATICPState *cp = &s->r100->cp;
    const uint32_t *data = cp->packet + 1;
    unsigned int n = cp->packet_len - 1;
    uint32_t header = cp->packet[0];
    uint8_t op;

    switch (header >> 30) {
    case 0:
        while (cp->packet_pos < cp->packet_len) {
            uint32_t reg = (header & 0x1fff) * 4;

            if (!(header & BIT(15))) {
                reg += (cp->packet_pos - 1) * 4;
            }
            ati_r100_reg_write(s, reg, cp->packet[cp->packet_pos++]);
            if (ati_cp_out_of_time(s)) {
                return cp->packet_pos == cp->packet_len;
            }
        }
        return true;
    case 1:
        ati_r100_reg_write(s, (header & 0x7ff) * 4, data[0]);
        ati_r100_reg_write(s, ((header >> 11) & 0x7ff) * 4, data[1]);
        return true;
    case 2:
        return true;
    }

    op = header >> 8;
    if (cp->packet_pos == 1) {
        trace_ati_cp_packet3(op, n);
    }
    switch (op) {
    case 0x10: /* NOP */
    case 0x24: /* LOAD_MICROCODE */
    case 0x26: /* WAIT_FOR_IDLE */
        return true;
    case 0x91 ... 0x9f:
    {
        unsigned int pos = cp->packet_pos - 1;
        bool done = ati_r100_2d_packet(s, op, data, n, &pos);

        cp->packet_pos = pos + 1;
        return done;
    }
    default:
        ati_3d_packet(s, op, data, n);
        return true;
    }
}

bool ati_cp_out_of_time(ATIVGAState *s)
{
    return get_clock() >= s->r100->cp.deadline;
}

static void cp_write_rptr(ATIVGAState *s)
{
    uint32_t addr = s->r100->regs[CP_RB_RPTR_ADDR / 4];
    uint32_t value;

    if (s->r100->regs[CP_RB_CNTL / 4] & RB_NO_UPDATE) {
        return;
    }
    value = cpu_to_le32(ati_swap32(s->r100->cp.rptr, addr));
    ati_mem_write(s, addr & ~3U, &value, sizeof(value));
}

/* Returns true when there is nothing left to do */
bool ati_cp_run(ATIVGAState *s)
{
    ATICPState *cp = &s->r100->cp;
    uint32_t old_rptr = cp->rptr;
    bool idle = false;

    if (cp->running) {
        return false;
    }

    cp->running = true;
    cp->deadline = get_clock() + (current_cpu ? CP_VCPU_TIME_NS :
                                                CP_TIMER_TIME_NS);
    do {
        if (!cp->packet_len && !cp_load_packet(s)) {
            idle = true;
            break;
        }
        if (cp_execute(s)) {
            cp->packet_len = 0;
        }
    } while (!ati_cp_out_of_time(s));
    cp->running = false;

    if (cp->rptr != old_rptr) {
        cp_write_rptr(s);
    }
    if (!idle) {
        timer_mod(cp->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                             CP_TIMER_PAUSE_NS);
    }
    return idle;
}

static void cp_timer(void *opaque)
{
    ATIVGAState *s = opaque;
    MemReentrancyGuard *guard = &DEVICE(s)->mem_reentrancy_guard;

    if (s->r100->cp.running) {
        /* The vCPU waits for the renderer. It goes on with the rest. */
        return;
    }
    if (ati_3d_busy(s) || !ati_3d_idle(s)) {
        /*
         * The same, or a packet could have to wait here for everything that
         * the renderer still has to do.
         */
        timer_mod(s->r100->cp.timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                                     CP_TIMER_PAUSE_NS);
        return;
    }
    /* Like in a register access, DMA must not get back to the registers */
    guard->engaged_in_io = true;
    ati_cp_run(s);
    guard->engaged_in_io = false;
}

static void cp_queue_write(ATIVGAState *s, ATICPQueue *q, uint32_t data)
{
    if (s->r100->cp.running) {
        qemu_log_mask(LOG_GUEST_ERROR, "ati: packet writes to the queue\n");
        return;
    }
    if (q->len == ARRAY_SIZE(q->buf)) {
        qemu_log_mask(LOG_GUEST_ERROR, "ati: queue overflow\n");
        return;
    }
    q->buf[q->len++] = data;
    if (q->len >= cp_packet_dwords(q->buf[0])) {
        ati_cp_run(s);
    }
}

bool ati_cp_reg_write(ATIVGAState *s, uint32_t addr, uint32_t data)
{
    ATICPState *cp = &s->r100->cp;

    switch (addr) {
    case CP_RB_BASE:
        cp->rptr = 0;
        return true;
    case CP_RB_RPTR_WR:
        cp->rptr = data;
        return true;
    case CP_RB_WPTR:
        trace_ati_cp_ring(cp->rptr, data);
        ati_cp_run(s);
        return true;
    case CP_IB_BUFSZ:
        data &= 0x7fffff;
        trace_ati_cp_ib(s->r100->regs[CP_IB_BASE / 4], data);
        if (cp->ib_len || data > CP_IB_MAX_DWORDS) {
            qemu_log_mask(LOG_GUEST_ERROR, "ati: bad indirect buffer\n");
            return true;
        }
        cp->ib_addr = s->r100->regs[CP_IB_BASE / 4] & ~3U;
        cp->ib_len = data;
        ati_cp_run(s);
        return true;
    case CP_ME_RAM_ADDR:
    case CP_ME_RAM_RADDR:
        cp->me_addr = data;
        return true;
    case CP_ME_RAM_DATAH:
        cp->me_ram[cp->me_addr].hi = data;
        return true;
    case CP_ME_RAM_DATAL:
        cp->me_ram[cp->me_addr++].lo = data;
        return true;
    /*
     * The queues take the dwords in the order of the writes. The driver of
     * Mac OS always uses the same few addresses.
     */
    case CP_CSQ_APER_PRIMARY ... CP_CSQ_APER_PRIMARY + 0x1fc:
        cp_queue_write(s, &cp->pio[0], data);
        return true;
    case CP_CSQ_APER_INDIRECT ... CP_CSQ_APER_INDIRECT + 0xfc:
        cp_queue_write(s, &cp->pio[1], data);
        return true;
    case SCRATCH_REG0 ... SCRATCH_REG5:
    {
        unsigned int i = (addr - SCRATCH_REG0) / 4;

        if (s->r100->regs[SCRATCH_UMSK / 4] & BIT(i)) {
            uint32_t value = cpu_to_le32(data);

            ati_mem_write(s, s->r100->regs[SCRATCH_ADDR / 4] + 4 * i, &value,
                          sizeof(value));
        }
        return true;
    }
    default:
        return false;
    }
}

bool ati_cp_reg_read(ATIVGAState *s, uint32_t addr, uint32_t *data)
{
    ATICPState *cp = &s->r100->cp;

    switch (addr) {
    case CP_RB_RPTR:
        *data = cp->rptr;
        return true;
    case CP_ME_RAM_DATAH:
        *data = cp->me_ram[cp->me_addr].hi;
        return true;
    case CP_ME_RAM_DATAL:
        *data = cp->me_ram[cp->me_addr++].lo;
        return true;
    case CP_CSQ_CNTL:
        /* The low byte is the number of free entries in the primary queue */
        *data = s->r100->regs[CP_CSQ_CNTL / 4] & 0xf0000000;
        if (cp->pio[0].len < ATI_CP_PACKET_DWORDS) {
            *data |= 0xc0;
        }
        return true;
    case CP_CSQ_STAT:
    case CP_STAT:
        *data = 0;
        return true;
    default:
        return false;
    }
}

void ati_cp_reset(ATIVGAState *s)
{
    ATICPState *cp = &s->r100->cp;

    timer_del(cp->timer);
    cp->packet_len = 0;
    cp->rptr = 0;
    s->r100->regs[CP_RB_WPTR / 4] = 0;
    cp->ib_len = 0;
    cp->pio[0].len = 0;
    cp->pio[1].len = 0;
    cp->me_addr = 0;
    memset(cp->me_ram, 0, sizeof(cp->me_ram));
}

void ati_cp_init(ATIVGAState *s)
{
    s->r100->cp.timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, cp_timer, s);
}

void ati_cp_exit(ATIVGAState *s)
{
    timer_free(s->r100->cp.timer);
}
