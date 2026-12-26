/*
 * ATI Radeon 9700 (R300): command processor, bus master and 3D packets
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <math.h>
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/units.h"
#include "qemu/rcu.h"
#include "system/memory_cached.h"
#include "ati_r300.h"
#include "trace.h"

/* ring packets between updates of the read pointer in memory */
#define RPTR_UPDATE_PACKETS     64

/* ---- the bus master ---- */

bool ati_r300_to_vram(ATIR300State *s, uint32_t addr, uint32_t *off,
                      uint32_t *avail)
{
    uint32_t loc = r300_reg(&s->r3, R_MC_FB_LOCATION);
    uint32_t base = loc << 16;

    if (addr < base || addr > (loc | 0xffff) || addr - base >= s->vram_size) {
        return false;
    }
    *off = addr - base;
    *avail = s->vram_size - *off;
    return true;
}

/*
 * Bus master access to RAM. Everything else is refused, as the usual functions
 * would take the BQL for it: device registers, but also a write to ROM.
 */
static bool bus_rw(dma_addr_t bus, uint8_t *buf, uint32_t len, bool write)
{
    while (len) {
        MemoryRegionCache cache;
        int64_t n = address_space_cache_init(&cache,
                                             &address_space_memory, bus, len,
                                             write);
        bool ok = n > 0 && cache.ptr;

        if (ok && write) {
            address_space_write_cached(&cache, 0, buf, n);
            address_space_cache_invalidate(&cache, 0, n);
        } else if (ok) {
            address_space_read_cached(&cache, 0, buf, n);
        }
        address_space_cache_destroy(&cache);
        if (!ok) {
            return false;
        }
        bus += n;
        buf += n;
        len -= n;
    }
    return true;
}

/* The address of system memory for one of PCI, up to the end of a page */
static bool pci_translate(ATIR300State *s, dma_addr_t *addr, bool write)
{
    AddressSpace *as = pci_get_address_space(PCI_DEVICE(s));
    IOMMUTLBEntry entry;

    RCU_READ_LOCK_GUARD();
    entry = address_space_get_iotlb_entry(as, *addr, write,
                                          MEMTXATTRS_UNSPECIFIED);
    *addr = entry.translated_addr | (*addr & entry.addr_mask);
    return entry.perm != IOMMU_NONE;
}

/*
 * Address in system memory of a card address that is not video memory. The card
 * has a page table of its own; AGP addresses go through the one of the bridge,
 * and not through an IOMMU.
 */
static bool bus_translate(ATIR300State *s, uint32_t addr, bool write,
                          dma_addr_t *bus)
{
    const uint32_t *regs = s->r3.regs;
    uint32_t agp = regs[R_MC_AGP_LOCATION / 4], pte;
    uint32_t lo = regs[R_AIC_LO_ADDR / 4], hi = regs[R_AIC_HI_ADDR / 4];

    if ((regs[R_AIC_CNTL / 4] & PCIGART_TRANSLATE_EN) && addr >= lo &&
        addr <= (hi | (ATI_R300_PAGE_SIZE - 1))) {
        uint32_t table = regs[R_AIC_PT_BASE_R300 / 4] ?:
                         regs[R_AIC_PT_BASE / 4];

        *bus = (dma_addr_t)table + ((addr - lo) >> 12) * 4;
        if (!pci_translate(s, bus, false) ||
            !bus_rw(*bus, (uint8_t *)&pte, 4, false)) {
            return false;
        }
        pte = le32_to_cpu(pte) & ~0xfffu;
        *bus = pte | (addr & 0xfff);
        return pte != 0 && pci_translate(s, bus, write);
    }
    if (agp && addr >= agp << 16 && addr <= (agp | 0xffff)) {
        return agp_translate(s->agp_bridge,
                             regs[R_AGP_BASE / 4] + (addr - (agp << 16)), bus);
    }
    *bus = addr;
    return pci_translate(s, bus, write);
}

static bool mc_rw(ATIR300State *s, uint32_t addr, uint8_t *buf, uint32_t len,
                  bool write)
{
    while (len) {
        uint32_t n = MIN(len, ATI_R300_PAGE_SIZE -
                              (addr & (ATI_R300_PAGE_SIZE - 1)));
        uint32_t off, avail;
        dma_addr_t bus;

        if (ati_r300_to_vram(s, addr, &off, &avail)) {
            n = MIN(len, avail);
            if (write) {
                memcpy(s->vram_ptr + off, buf, n);
                ati_r300_vram_written(s, off, n);
            } else {
                memcpy(buf, s->vram_ptr + off, n);
            }
        } else if (!bus_translate(s, addr, write, &bus) ||
                   !bus_rw(bus, buf, n, write)) {
            qemu_log_mask(LOG_GUEST_ERROR, "ati-r300: %s of unmapped card "
                          "address 0x%08x\n", write ? "write" : "read", addr);
            return false;
        }
        buf += n;
        addr += n;
        len -= n;
    }
    return true;
}

bool ati_r300_mc_read(ATIR300State *s, uint32_t addr, void *dst, uint32_t len)
{
    return mc_rw(s, addr, dst, len, false);
}

bool ati_r300_mc_write(ATIR300State *s, uint32_t addr, const void *src,
                       uint32_t len)
{
    return mc_rw(s, addr, (uint8_t *)src, len, true);
}

static void bus_cache_flush(ATIR300State *s)
{
    for (int i = 0; i < ATI_R300_BUS_CACHE; i++) {
        s->bus_cache[i].addr = 1;
    }
}

/* mc_read for the many small reads of vertex data. */
static bool draw_read(void *opaque, uint32_t addr, void *dst, uint32_t len)
{
    ATIR300State *s = opaque;
    uint32_t page = addr & ~(ATI_R300_PAGE_SIZE - 1), off, avail;
    unsigned slot = (page >> ATI_R300_PAGE_BITS) % ATI_R300_BUS_CACHE;

    if (ati_r300_to_vram(s, addr, &off, &avail) && len <= avail) {
        memcpy(dst, s->vram_ptr + off, len);
        return true;
    }
    if (((addr + len - 1) ^ addr) & ~(ATI_R300_PAGE_SIZE - 1)) {
        return mc_rw(s, addr, dst, len, false);
    }
    if (s->bus_cache[slot].addr != page) {
        s->bus_cache[slot].addr = 1;
        if (!mc_rw(s, page, s->bus_cache[slot].data, ATI_R300_PAGE_SIZE,
                   false)) {
            return false;
        }
        s->bus_cache[slot].addr = page;
    }
    memcpy(dst, s->bus_cache[slot].data + (addr - page), len);
    return true;
}

void ati_r300_swap_row(uint8_t *p, uint32_t addr, uint32_t len, unsigned mode)
{
    static const uint8_t lanes[4] = { 0, 1, 3, 2 };
    unsigned x = lanes[mode & 3];

    if (!x) {
        return;
    }
    if (!(addr & 3)) {
        for (; len >= 4; len -= 4, p += 4) {
            stl_he_p(p, r300_swap32(ldl_he_p(p), mode));
        }
    }
    if (len) {
        /* what is left of a dword, or a row that starts within one */
        g_autofree uint8_t *t = g_memdup2(p, len);

        for (uint32_t i = 0; i < len; i++) {
            uint32_t j = ((addr + i) ^ x) - addr;

            p[i] = j < len ? t[j] : t[i];
        }
    }
}

/* ---- synchronization with the renderer ---- */

void ati_r300_finish(ATIR300State *s)
{
    if (!s->render_pending) {
        return;
    }
    s->ops->finish(s->renderer);
    s->render_pending = false;
    for (unsigned i = 0; i < s->num_rendered; i++) {
        ati_r300_vram_written(s, s->rendered[i].lo,
                              s->rendered[i].hi - s->rendered[i].lo);
    }
    s->num_rendered = 0;
}

static void note_rendered(ATIR300State *s, const R300Target *t, uint32_t rows)
{
    uint32_t lo = t->vram_off, hi = lo + t->pitch * rows;
    uint32_t gen = qatomic_add_fetch(&s->gen, 1);

    if (lo >= s->vram_size) {
        return;                         /* the staging area */
    }
    /* copies of textures are stale from now on ... */
    for (uint32_t p = lo >> ATI_R300_PAGE_BITS;
         p <= (hi - 1) >> ATI_R300_PAGE_BITS; p++) {
        qatomic_set(&s->page_gen[p], gen);
    }
    /* ... but the display waits until the pixels are there */
    for (unsigned i = 0; i < s->num_rendered; i++) {
        if (lo <= s->rendered[i].hi && s->rendered[i].lo <= hi) {
            s->rendered[i].lo = MIN(s->rendered[i].lo, lo);
            s->rendered[i].hi = MAX(s->rendered[i].hi, hi);
            return;
        }
    }
    s->rendered[s->num_rendered].lo = lo;
    s->rendered[s->num_rendered++].hi = hi;
}

/* ---- draws ---- */

static bool draw_to_vram(void *opaque, uint32_t addr, uint32_t *off,
                         uint32_t *avail)
{
    return ati_r300_to_vram(opaque, addr, off, avail);
}

static bool draw_target(void *opaque, uint32_t addr, uint32_t *off,
                        uint32_t *avail)
{
    ATIR300State *s = opaque;

    for (int i = 0; i < ARRAY_SIZE(s->staged); i++) {
        if (s->staged[i].size && addr == s->staged[i].addr) {
            *off = s->staged[i].off;
            *avail = s->staged[i].size;
            return true;
        }
    }
    return ati_r300_to_vram(s, addr, off, avail);
}

/*
 * Bring in the texels that are not in video memory, and tell the renderer how
 * recent those are that are. The swapper sits at the bus interface: it does
 * not apply to textures in video memory.
 */
static bool prepare_textures(ATIR300State *s, R300Draw *d)
{
    uint32_t room = ATI_R300_MAX_STAGED;

    for (int i = 0; i < R300_NUM_TEX; i++) {
        R300Texture *t = &d->tex[i];
        uint8_t *p;

        if (!t->bound) {
            continue;
        }
        trace_ati_r300_texture(i, r300_reg(&s->r3, R_TX_OFFSET_0 + 4 * i),
                               r300_reg(&s->r3, R_TX_FORMAT0_0 + 4 * i),
                               r300_reg(&s->r3, R_TX_FORMAT1_0 + 4 * i),
                               t->level_pitch[0]);
        if (t->vram_off == ~0u) {
            uint32_t txo = r300_reg(&s->r3, R_TX_OFFSET_0 + 4 * i);

            if (t->size > room) {
                return false;
            }
            room -= t->size;
            p = s->ops->stage(s->renderer, t->size, &t->stage);
            if (!p || !ati_r300_mc_read(s, t->addr, p, t->size)) {
                return false;
            }
            ati_r300_swap_row(p, 0, t->size, txo & 3);
            t->data = p;
            continue;
        }
        for (uint32_t k = t->vram_off >> ATI_R300_PAGE_BITS;
             k <= (t->vram_off + t->size - 1) >> ATI_R300_PAGE_BITS; k++) {
            t->version = MAX(t->version, qatomic_read(&s->page_gen[k]));
        }
    }
    return true;
}

/*
 * RB3D_AARESOLVE: a draw that copies the colour buffer to another one,
 * averaging samples. Every buffer has a single sample here.
 */
static void aa_resolve(ATIR300State *s, const R300Draw *d)
{
    const R300Target *src = &d->target[0];
    uint32_t dst = r300_reg(&s->r3, R_RB3D_AARESOLVE_OFFSET) & ~0x1fu;
    uint32_t bpp = r300_cb_bpp(src->view), off, avail;
    uint32_t pitch = (r300_reg(&s->r3, R_RB3D_AARESOLVE_PITCH) & 0x3ffe) * bpp;
    float box[4] = { R300_MAX_DIM, R300_MAX_DIM, 0, 0 };
    uint32_t x0, y0, x1, y1;

    if (!d->fs.num_targets || !pitch ||
        !ati_r300_to_vram(s, dst, &off, &avail)) {
        return;
    }
    for (uint32_t i = 0; i < d->num_verts; i++) {
        const float *p = d->verts[(size_t)i * d->stride];
        float w = p[3] != 0.0f ? p[3] : 1.0f;
        float x = (p[0] / w + 1.0f) * (R300_MAX_DIM / 2);
        float y = (1.0f - p[1] / w) * (R300_MAX_DIM / 2);

        box[0] = fminf(box[0], x);
        box[1] = fminf(box[1], y);
        box[2] = fmaxf(box[2], x);
        box[3] = fmaxf(box[3], y);
    }
    for (int i = 0; i < 4; i++) {
        box[i] = fminf(fmaxf(box[i] + 0.5f, 0), R300_MAX_DIM);
    }
    x0 = MAX((uint32_t)box[0], d->scissor[0]);
    y0 = MAX((uint32_t)box[1], d->scissor[1]);
    x1 = MIN(MIN((uint32_t)box[2], d->scissor[2]), pitch / bpp);
    y1 = MIN(MIN((uint32_t)box[3], d->scissor[3]), avail / pitch);
    if (x0 >= x1 || y0 >= y1) {
        return;
    }
    ati_r300_finish(s);
    for (uint32_t y = y0; y < y1; y++) {
        memmove(s->vram_ptr + off + y * pitch + x0 * bpp,
                s->vram_ptr + src->vram_off + y * src->pitch + x0 * bpp,
                (x1 - x0) * bpp);
    }
    ati_r300_vram_written(s, off + y0 * pitch, (y1 - y0) * pitch);
}

/*
 * Render targets that are not in video memory (Mac OS X moves surfaces out
 * that way, Mesa reads pixels back through them) are drawn to a copy in the
 * memory behind it. The rows needed follow from the scissor.
 */
static bool stage_target(ATIR300State *s, unsigned which, uint32_t addr,
                         uint32_t pitch, unsigned swap)
{
    uint32_t br = r300_reg(&s->r3, R_SC_SCISSORS_BR), off, avail;
    uint32_t rows = MAX((br >> 13) & 0x1fff, SC_COORD_OFFSET) -
                    SC_COORD_OFFSET + 1;
    uint32_t room = ATI_R300_SCRATCH_SIZE / ARRAY_SIZE(s->staged);
    uint8_t *p;

    if (ati_r300_to_vram(s, addr, &off, &avail)) {
        return true;
    }
    if (!pitch || (uint64_t)pitch * rows > room) {
        return false;
    }
    off = s->vram_size + which * room;
    p = s->vram_ptr + off;
    ati_r300_finish(s);
    if (!ati_r300_mc_read(s, addr, p, pitch * rows)) {
        return false;
    }
    ati_r300_swap_row(p, 0, pitch * rows, swap);
    s->staged[which].addr = addr;
    s->staged[which].off = off;
    s->staged[which].size = pitch * rows;
    s->staged[which].swap = swap;
    return true;
}

static void unstage_targets(ATIR300State *s)
{
    for (int i = 0; i < ARRAY_SIZE(s->staged); i++) {
        uint32_t size = s->staged[i].size;
        uint8_t *p = s->vram_ptr + s->staged[i].off;

        if (size) {
            ati_r300_finish(s);
            s->staged[i].size = 0;
            ati_r300_swap_row(p, 0, size, s->staged[i].swap);
            ati_r300_mc_write(s, s->staged[i].addr, p, size);
        }
    }
}

static void draw_3d(ATIR300State *s, uint32_t vf, const uint32_t *data,
                    uint32_t ndata)
{
    bool resolve = r300_reg(&s->r3, R_RB3D_AARESOLVE_CTL) & 1;
    R300DrawEnv env = {
        .opaque = s,
        .read = draw_read,
        .to_vram = draw_to_vram,
        .target_to_vram = draw_target,
        .gpu_vertex_shading = s->ops->gpu_vertex_shading && !resolve,
    };
    uint32_t cb = r300_reg(&s->r3, R_RB3D_COLOROFFSET0) & ~0x1fu;
    uint32_t cb_pitch = r300_reg(&s->r3, R_RB3D_COLORPITCH0);
    uint32_t zb_pitch = r300_reg(&s->r3, R_ZB_DEPTHPITCH);
    unsigned zb_bpp = (r300_reg(&s->r3, R_ZB_FORMAT) & 0xf) < 2 ? 2 : 4;
    const char *err;
    R300Draw d;

    bus_cache_flush(s);
    if ((r300_reg(&s->r3, R_RB3D_COLOR_CHANNEL_MASK) & 0xf &&
         !stage_target(s, 0, cb,
                       (cb_pitch & 0x3ffe) * r300_cb_format_bpp(cb_pitch),
                       COLORPITCH_ENDIAN(cb_pitch))) ||
        ((r300_reg(&s->r3, R_ZB_CNTL) & (ZB_STENCIL_ENABLE | ZB_Z_ENABLE)) &&
         !stage_target(s, 1, r300_reg(&s->r3, R_ZB_DEPTHOFFSET) & ~0x1fu,
                       (zb_pitch & 0x3ffc) * zb_bpp,
                       COLORPITCH_ENDIAN(zb_pitch)))) {
        trace_ati_r300_draw_skipped(vf, "render target in bus memory");
        goto out;
    }

    err = r300_draw_build(&s->r3, &env, vf, data, ndata, &d);
    if (err) {
        trace_ati_r300_draw_skipped(vf, err);
        goto out;
    }
    trace_ati_r300_draw(vf, cb, cb_pitch, r300_reg(&s->r3, R_US_OUT_FMT_0),
                        d.num_tri_indices, d.num_line_indices);
    if (resolve) {
        aa_resolve(s, &d);
        r300_draw_clear(&d);
        goto out;
    }
    if (s->num_rendered + R300_NUM_TARGETS + 1 > ARRAY_SIZE(s->rendered)) {
        /* now, as staged texels do not outlive this */
        ati_r300_finish(s);
    }
    if (prepare_textures(s, &d)) {
        d.u.flags |= s->zpass_active ? R300_U_COUNT : 0;
        s->render_pending = true;
        for (int i = 0; i < d.fs.num_targets; i++) {
            note_rendered(s, &d.target[i], d.scissor[3]);
        }
        if (d.fs.depth_bpp) {
            note_rendered(s, &d.depth, d.scissor[3]);
            if (s->zbuffer_off != d.depth.vram_off) {
                s->zbuffer_off = d.depth.vram_off;
                s->zbuffer_rows = 0;
            }
            s->zbuffer_rows = MAX(s->zbuffer_rows, d.scissor[3]);
        }
        s->ops->draw(s->renderer, &d);
    } else {
        trace_ati_r300_draw_skipped(vf, "texture in bus memory");
        s->render_pending = true;       /* also for what has been staged */
        ati_r300_finish(s);
    }
    r300_draw_clear(&d);

out:
    unstage_targets(s);
}

/* Indices from memory: the draw and the buffer come in two packets. */
static void draw_indexed(ATIR300State *s)
{
    uint32_t n = MIN(s->idx_buffer[1], 65536);
    unsigned swap = r300_reg(&s->r3, R_VAP_CNTL_STATUS) & 3;
    g_autofree uint32_t *idx = g_new(uint32_t, n + 1);
    uint32_t off, avail;

    if (ati_r300_to_vram(s, s->idx_buffer[0], &off, &avail)) {
        swap = 0;                       /* as for vertices, see fetch_setup() */
    }
    if (ati_r300_mc_read(s, s->idx_buffer[0] & ~3u, idx, n * 4)) {
        for (uint32_t i = 0; i < n; i++) {
            idx[i] = r300_swap32(le32_to_cpu(idx[i]), swap);
        }
        draw_3d(s, s->idx_vf, idx, n);
    }
    s->idx_vf = 0;
    s->idx_buffer_valid = false;
}

/* Fill the first rows of a surface with a pixel value. */
static void fill_rows(ATIR300State *s, uint32_t addr, uint32_t pitch,
                      uint32_t rows, unsigned bpp, uint32_t val)
{
    uint32_t off, avail;

    if (!pitch || !rows || !ati_r300_to_vram(s, addr, &off, &avail)) {
        return;
    }
    rows = MIN(rows, avail / pitch);
    ati_r300_finish(s);
    if (bpp == 2) {
        val = (val & 0xffff) * 0x10001;
    }
    for (uint32_t i = 0; i < pitch * rows; i += 4) {
        stl_le_p(s->vram_ptr + off + i, val);
    }
    ati_r300_vram_written(s, off, pitch * rows);
}

static uint32_t scissor_rows(ATIR300State *s)
{
    uint32_t y = (r300_reg(&s->r3, R_SC_SCISSORS_BR) >> 13) & 0x1fff;

    return y < SC_COORD_OFFSET ? 0 : MIN(y - SC_COORD_OFFSET + 1, R300_MAX_DIM);
}

/*
 * The fast clears set the state of all tiles in on-chip memory to "cleared".
 * There is no such memory here, so the clear value goes into the buffer.
 */
static void clear_zmask(ATIR300State *s)
{
    uint32_t addr = r300_reg(&s->r3, R_ZB_DEPTHOFFSET) & ~0x1fu, off, avail;
    unsigned bpp = (r300_reg(&s->r3, R_ZB_FORMAT) & 0xf) < 2 ? 2 : 4;
    uint32_t rows = scissor_rows(s);

    if (ati_r300_to_vram(s, addr, &off, &avail) && off == s->zbuffer_off) {
        rows = MAX(rows, s->zbuffer_rows);
    }
    fill_rows(s, addr, (r300_reg(&s->r3, R_ZB_DEPTHPITCH) & 0x3ffc) * bpp,
              rows, bpp, r300_reg(&s->r3, R_ZB_DEPTHCLEARVALUE));
}

static void clear_cmask(ATIR300State *s)
{
    uint32_t pitch = r300_reg(&s->r3, R_RB3D_COLORPITCH0);
    uint32_t v = r300_reg(&s->r3, R_RB3D_COLOR_CLEAR_VALUE);
    unsigned bpp;

    switch (COLORPITCH_FORMAT(pitch)) {
    case CF_ARGB8888:
        bpp = 4;
        break;
    case CF_RGB565:
        bpp = 2;
        v = ((v >> 8) & 0xf800) | ((v >> 5) & 0x07e0) | ((v >> 3) & 0x001f);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "ati-r300: fast clear of colour format %u\n",
                      COLORPITCH_FORMAT(pitch));
        return;
    }
    fill_rows(s, r300_reg(&s->r3, R_RB3D_COLOROFFSET0) & ~0x1fu,
              (pitch & 0x3ffe) * bpp, scissor_rows(s), bpp, v);
}

/*
 * Occlusion queries: writing ZB_ZPASS_DATA sets the counter, writing
 * ZB_ZPASS_ADDR makes the pixel pipes selected by SU_REG_DEST store theirs.
 * Drivers add up all pipes; the first one has everything here.
 */
void ati_r300_zpass_start(ATIR300State *s, uint32_t val)
{
    ati_r300_finish(s);
    s->ops->zpass(s->renderer, val);
    s->zpass_active = true;
}

void ati_r300_zpass_store(ATIR300State *s, uint32_t addr)
{
    uint32_t dest = r300_reg(&s->r3, R_SU_REG_DEST), n, off, avail;

    ati_r300_finish(s);
    n = s->ops->zpass(s->renderer, 0);
    s->ops->zpass(s->renderer, n);
    s->zpass_active = false;
    if (dest && !(dest & 1)) {
        n = 0;
    }
    addr &= ~3u;
    if (!ati_r300_to_vram(s, addr, &off, &avail)) {
        n = r300_swap32(n, r300_reg(&s->r3, R_ZB_DEPTHPITCH) >> 19);
    }
    n = cpu_to_le32(n);
    ati_r300_mc_write(s, addr, &n, 4);
}

/* ---- packets ---- */

static void packet3(ATIR300State *s, unsigned op, const uint32_t *d,
                    uint32_t n)
{
    trace_ati_r300_packet3(op, n);
    if (ati_r300_2d_packet(s, op, d, n)) {
        return;
    }
    switch (op) {
    case P3_NOP:
    case P3_3D_CLEAR_HIZ:               /* nothing hierarchical is kept */
        break;
    case P3_3D_LOAD_VBPNTR:
        /* the body is the contents of the array registers */
        for (uint32_t i = 0; i < MIN(n, 25); i++) {
            r300_state_write(&s->r3, R_VAP_VTX_NUM_ARRAYS + 4 * i, d[i]);
        }
        break;
    case P3_3D_DRAW_VBUF_2:
    case P3_3D_DRAW_IMMD_2:
        draw_3d(s, d[0], d + 1, n - 1);
        break;
    case P3_3D_DRAW_INDX_2:
        if (n > 1 || VF_WALK(d[0]) != VF_WALK_INDICES) {
            draw_3d(s, d[0], d + 1, n - 1);
            break;
        }
        s->idx_vf = d[0];
        if (s->idx_buffer_valid) {
            draw_indexed(s);
        }
        break;
    case P3_INDX_BUFFER:
        if (n < 3) {
            break;
        }
        s->idx_buffer[0] = d[1];
        s->idx_buffer[1] = d[2] & 0xffffff;
        s->idx_buffer_valid = true;
        if (s->idx_vf) {
            draw_indexed(s);
        }
        break;
    case P3_3D_CLEAR_ZMASK:
        clear_zmask(s);
        break;
    case P3_3D_CLEAR_CMASK:
        clear_cmask(s);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "ati-r300: type 3 packet 0x%02x\n", op);
        break;
    }
}

uint32_t ati_r300_packet_size(uint32_t header)
{
    switch (header >> 30) {
    case 1:
        return 3;
    case 2:
        return 1;
    default:
        return 2 + ((header >> 16) & 0x3fff);
    }
}

static void execute_packet(ATIR300State *s, const uint32_t *p)
{
    uint32_t header = p[0], n = ati_r300_packet_size(header) - 1, reg;
    bool nested = s->cp_in_packet;

    if (!nested) {
        s->budget = ATI_R300_PACKET_PIXELS;
    }
    s->cp_in_packet = true;
    switch (header >> 30) {
    case 0:
        reg = (header & 0x1fff) * 4;
        for (uint32_t i = 0; i < n; i++) {
            ati_r300_reg_write(s, reg, p[1 + i]);
            /* bit 15: all to the same register */
            if (!(header & 0x8000)) {
                reg = (reg + 4) & 0x7ffc;
            }
        }
        break;
    case 1:
        ati_r300_reg_write(s, (header & 0x7ff) * 4, p[1]);
        ati_r300_reg_write(s, ((header >> 11) & 0x7ff) * 4, p[2]);
        break;
    case 3:
        packet3(s, (header >> 8) & 0xff, p + 1, n);
        break;
    }
    s->cp_in_packet = nested;
}

/* Packets written to the FIFO registers by the CPU. */
void ati_r300_cp_pio(ATIR300State *s, uint32_t val)
{
    s->pio_packet[s->pio_count++] = val;
    if (s->pio_count == ati_r300_packet_size(s->pio_packet[0])) {
        s->pio_count = 0;
        execute_packet(s, s->pio_packet);
        ati_r300_finish(s);
    }
}

/*
 * One packet, or one register write, can ask for hours of work, and nobody
 * gets the lock before it is done. Real ones stay far below the limit.
 */
bool ati_r300_spend(ATIR300State *s, uint32_t pixels)
{
    if (pixels > s->budget) {
        qemu_log_mask(LOG_GUEST_ERROR, "ati-r300: too much work at once\n");
        s->budget = 0;
        return false;
    }
    s->budget -= pixels;
    return true;
}

/* ---- the ring and indirect buffers ---- */

static uint32_t ring_size(ATIR300State *s)
{
    unsigned order = r300_reg(&s->r3, R_CP_RB_CNTL) & RB_BUFSZ_MASK;

    /* log2 of the size in quadwords; CP_RB_WPTR has 23 bits */
    return order && order <= 22 ? 2u << order : 0;
}

/*
 * Command dwords at card address addr, of which at least n and up to avail
 * are there to be read.
 */
static bool cp_fetch(ATIR300State *s, uint32_t addr, uint32_t *dst, uint32_t n,
                     uint32_t avail)
{
    unsigned swap = r300_reg(&s->r3, R_CP_RB_CNTL) >> RB_BUF_SWAP_SHIFT;

    while (n) {
        uint32_t skip = (addr - s->cp_fetch.addr) / 4, have;

        if (addr < s->cp_fetch.addr || skip >= s->cp_fetch.count) {
            have = MIN(avail, ARRAY_SIZE(s->cp_fetch.data));
            s->cp_fetch.count = 0;
            if (!ati_r300_mc_read(s, addr, s->cp_fetch.data, have * 4)) {
                return false;
            }
            for (uint32_t i = 0; i < have; i++) {
                s->cp_fetch.data[i] =
                    r300_swap32(le32_to_cpu(s->cp_fetch.data[i]), swap);
            }
            s->cp_fetch.addr = addr;
            s->cp_fetch.count = have;
            skip = 0;
        }
        have = MIN(n, s->cp_fetch.count - skip);
        memcpy(dst, s->cp_fetch.data + skip, have * 4);
        dst += have;
        addr += have * 4;
        n -= have;
        avail -= have;
    }
    return true;
}

static void rptr_writeback(ATIR300State *s)
{
    uint32_t reg = r300_reg(&s->r3, R_CP_RB_RPTR_ADDR);
    uint32_t val = cpu_to_le32(r300_swap32(s->cp_rptr, reg));

    s->cp_packets = 0;
    if ((reg & ~3u) &&
        !(r300_reg(&s->r3, R_CP_RB_CNTL) & RB_NO_UPDATE)) {
        ati_r300_mc_write(s, reg & ~3u, &val, 4);
    }
}

/* SCRATCH_REGn tells the driver how far the card has got. */
void ati_r300_cp_scratch(ATIR300State *s, unsigned n)
{
    uint32_t addr = r300_reg(&s->r3, R_SCRATCH_ADDR) & ~0x1fu;
    uint32_t val = cpu_to_le32(r300_reg(&s->r3, R_SCRATCH_REG0 + 4 * n));

    if ((r300_reg(&s->r3, R_SCRATCH_UMSK) >> n) & 1) {
        ati_r300_mc_write(s, addr + 4 * n, &val, 4);
    }
}

void ati_r300_cp_dma(ATIR300State *s)
{
    uint32_t src = r300_reg(&s->r3, R_CP_DMA_SRC);
    uint32_t dst = r300_reg(&s->r3, R_CP_DMA_DST);
    uint32_t len = r300_reg(&s->r3, R_CP_DMA_CMD) & CP_DMA_COUNT_MASK;
    g_autofree uint8_t *buf = g_malloc(MAX(len, 1));

    if (!ati_r300_spend(s, len / 4)) {
        return;
    }
    ati_r300_finish(s);
    if (ati_r300_mc_read(s, src, buf, len)) {
        ati_r300_mc_write(s, dst, buf, len);
    }
}

void ati_r300_cp_start_ib(ATIR300State *s, uint32_t addr, uint32_t dwords)
{
    if (s->cp_in_ib) {
        /* an indirect buffer cannot start another one */
        qemu_log_mask(LOG_GUEST_ERROR, "ati-r300: nested indirect buffer\n");
        return;
    }
    s->cp_ib_addr = addr & ~3u;
    s->cp_ib_left = dwords & CP_IB_BUFSZ_MASK;
    s->cp_fetch.count = 0;
    ati_r300_cp_kick(s);
}

static bool ring_ready(ATIR300State *s, uint32_t wptr)
{
    uint32_t size = ring_size(s);

    return wptr < size && s->cp_rptr < size && wptr != s->cp_rptr;
}

/* Execute one packet. False if there is none, or not all of it. */
static bool cp_step(ATIR300State *s)
{
    uint32_t size = ring_size(s), base = r300_reg(&s->r3, R_CP_RB_BASE);
    uint32_t wptr, avail, n;

    if (s->cp_ib_left) {
        uint32_t *p = s->cp_packet;

        if (!cp_fetch(s, s->cp_ib_addr, p, 1, s->cp_ib_left)) {
            s->cp_ib_left = 0;
            return true;
        }
        n = ati_r300_packet_size(p[0]);
        if (n > s->cp_ib_left ||
            !cp_fetch(s, s->cp_ib_addr, p, n, s->cp_ib_left)) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "ati-r300: indirect buffer ends within a packet\n");
            s->cp_ib_left = 0;
            return true;
        }
        s->cp_ib_addr += n * 4;
        s->cp_ib_left -= n;
        s->cp_in_ib = true;
        execute_packet(s, p);
        s->cp_in_ib = false;
        return true;
    }

    wptr = qatomic_read(&s->cp_wptr);
    if (!ring_ready(s, wptr)) {
        return false;
    }
    avail = (wptr - s->cp_rptr) & (size - 1);
    n = 1;
    for (uint32_t done = 0; done < n;) {
        /* the ring wraps around */
        uint32_t at = (s->cp_rptr + done) & (size - 1);
        uint32_t run = MIN(avail - done, size - at);

        if (!cp_fetch(s, base + at * 4, s->cp_packet + done,
                      MIN(n - done, run), run)) {
            qatomic_set(&s->cp_rptr, wptr);
            return true;
        }
        if (!done) {
            n = ati_r300_packet_size(s->cp_packet[0]);
            if (n > avail) {
                if (n >= size) {        /* it will never be complete */
                    qatomic_set(&s->cp_rptr, wptr);
                }
                s->cp_stalled = wptr;
                return false;
            }
            done = 1;
        } else {
            done += MIN(n - done, run);
        }
    }
    execute_packet(s, s->cp_packet);
    qatomic_set(&s->cp_rptr, (s->cp_rptr + n) & (size - 1));
    if (++s->cp_packets == RPTR_UPDATE_PACKETS) {
        rptr_writeback(s);
    }
    return true;
}

static bool cp_has_work(ATIR300State *s)
{
    uint32_t wptr = qatomic_read(&s->cp_wptr);

    return s->cp_ib_left || (ring_ready(s, wptr) && wptr != s->cp_stalled);
}

/*
 * The driver has invalidated the texture caches, so copies of textures have
 * to be compared with what the CPU has written since. Finding that out takes
 * the BQL. The lock is not held on return.
 */
static void cp_harvest(ATIR300State *s)
{
    s->harvest = false;
    if (!s->direct) {
        qemu_mutex_unlock(&s->lock);
        return;                         /* the CPU's writes were seen */
    }
    qemu_event_reset(&s->harvested);
    qemu_mutex_unlock(&s->lock);
    qatomic_or(&s->bql_work, WORK_HARVEST);
    qemu_bh_schedule(s->bh);
    qemu_event_wait(&s->harvested);
}

static void *cp_thread(void *opaque)
{
    ATIR300State *s = opaque;
    bool work = false;

    rcu_register_thread();
    for (;;) {
        if (!work) {
            qemu_event_wait(&s->cp_event);
        }
        qemu_event_reset(&s->cp_event);
        qemu_mutex_lock(&s->lock);
        if (s->cp_exit) {
            break;
        }
        while (!s->cp_paused && cp_step(s)) {
            if (qatomic_read(&s->bql_work)) {
                qemu_bh_schedule(s->bh);
            }
            if (s->harvest) {
                cp_harvest(s);
                qemu_mutex_lock(&s->lock);
            }
            if (s->cp_exit) {
                break;
            }
            if (qatomic_read(&s->waiters)) {
                /* the mutex is not fair: step aside */
                qemu_mutex_unlock(&s->lock);
                while (qatomic_read(&s->waiters)) {
                    g_thread_yield();
                }
                qemu_mutex_lock(&s->lock);
            }
        }
        ati_r300_finish(s);
        if (!s->cp_paused) {
            rptr_writeback(s);
        }
        /* idle, for everyone who does not see that CP_RB_WPTR has moved */
        qatomic_set_mb(&s->cp_running, false);
        work = !s->cp_paused && cp_has_work(s);
        if (work) {
            /* The last kick may have come before that, so say it again */
            qatomic_set(&s->cp_running, true);
        }
        qemu_mutex_unlock(&s->lock);
    }
    qemu_mutex_unlock(&s->lock);
    rcu_unregister_thread();
    return NULL;
}

/* There may be something to do. */
void ati_r300_cp_kick(ATIR300State *s)
{
    qatomic_set(&s->cp_running, true);
    qemu_event_set(&s->cp_event);
}

/* The thread stops between two packets, with nothing left to be drawn. */
void ati_r300_cp_pause(ATIR300State *s, bool pause)
{
    ati_r300_lock(s);
    s->cp_paused = pause;
    ati_r300_finish(s);
    ati_r300_unlock(s);
    if (!pause) {
        ati_r300_cp_kick(s);
    }
}

/* The thread is paused, or there is none yet. */
void ati_r300_cp_reset(ATIR300State *s)
{
    s->cp_rptr = s->cp_wptr = 0;
    s->cp_stalled = 0;
    s->cp_ib_left = 0;
    s->cp_in_ib = false;
    s->cp_fetch.count = 0;
    s->cp_packets = 0;
    s->pio_count = 0;
    s->idx_vf = 0;
    s->idx_buffer_valid = false;
    s->zpass_active = false;
    s->zbuffer_rows = 0;
}

void ati_r300_cp_init(ATIR300State *s)
{
    s->cp_packet = g_new(uint32_t, ATI_R300_MAX_PACKET);
    s->pio_packet = g_new(uint32_t, ATI_R300_MAX_PACKET);
    s->bus_cache = g_malloc_n(ATI_R300_BUS_CACHE, sizeof(*s->bus_cache));
    qemu_event_init(&s->cp_event, false);
    qemu_event_init(&s->harvested, true);
    ati_r300_cp_reset(s);
    qemu_thread_create(&s->cp_thread, "ati-r300-cp", cp_thread, s,
                       QEMU_THREAD_JOINABLE);
}

void ati_r300_cp_exit(ATIR300State *s)
{
    ati_r300_lock(s);
    s->cp_exit = true;
    ati_r300_unlock(s);
    qemu_event_set(&s->cp_event);
    qemu_event_set(&s->harvested);
    qemu_thread_join(&s->cp_thread);
    qemu_event_destroy(&s->cp_event);
    qemu_event_destroy(&s->harvested);
    g_free(s->cp_packet);
    g_free(s->pio_packet);
    g_free(s->bus_cache);
}
