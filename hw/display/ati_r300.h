/*
 * ATI Radeon 9700 (R300): device state shared by its parts
 *
 *   ati_r300.c      PCI device, registers, apertures, display
 *   ati_r300_cp.c   command processor, bus master, 3D packets
 *   ati_r300_2d.c   2D engine
 *   r300/           3D pipeline and renderers
 *
 * Threads and locks
 *
 * The command processor has a thread of its own, so that the guest goes on
 * while its commands are carried out, as with a real card. @lock protects
 * the registers and all engine state. The thread holds it while it executes a
 * packet and lets others in between packets. It never takes the BQL, and
 * reaches guest memory only with transactions that cannot end up in another
 * device, so the lock order is BQL, then @lock.
 *
 * Work that needs the BQL (interrupts, memory regions, the console) is noted
 * in @bql_work and done by whoever may take the BQL: right away by a CPU that
 * writes a register, from a bottom half for the command processor.
 *
 * Fields read without the lock are accessed with qatomic_*().
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DISPLAY_ATI_R300_H
#define HW_DISPLAY_ATI_R300_H

#include "hw/display/i2c-ddc.h"
#include "hw/i2c/bitbang_i2c.h"
#include "hw/pci/agp.h"
#include "hw/pci/pci_device.h"
#include "qemu/thread.h"
#include "qemu/timer.h"
#include "ui/console.h"
#include "r300/r300.h"

#define TYPE_ATI_R300 "ati-radeon-9700"
OBJECT_DECLARE_SIMPLE_TYPE(ATIR300State, ATI_R300)

#define ATI_R300_MMIO_SIZE      (64 * KiB)
#define ATI_R300_SCRATCH_SIZE   (32 * MiB)  /* render targets on the bus */
#define ATI_R300_MAX_STAGED     (512 * MiB) /* of textures, for one draw */
#define ATI_R300_PACKET_PIXELS  (1u << 26)  /* 8191x8191, about 0.3 s */
#define ATI_R300_PAGE_BITS      12
#define ATI_R300_PAGE_SIZE      (1u << ATI_R300_PAGE_BITS)
#define ATI_R300_MAX_PACKET     0x4001      /* dwords, with the header */
#define ATI_R300_BUS_CACHE      16
#define ATI_R300_CURSOR_SIZE    64
#define ATI_R300_LINE_SIZE      (0x4000 * 4)    /* the 2D engine's limit */

/* bql_work */
#define WORK_IRQ                (1u << 0)
#define WORK_APERTURES          (1u << 1)
#define WORK_CURSOR             (1u << 2)
#define WORK_CURSOR_MOVE        (1u << 3)
#define WORK_VBLANK             (1u << 4)
#define WORK_HARVEST            (1u << 5)

/* The registers of QEMU's VGA that its Mac OS display driver relies on. */
typedef struct ATIR300Vbe {
    uint16_t index[16];         /* Bochs DISPI registers */
    uint8_t dac_write, dac_read, dac_sub;
    uint8_t dac_latch[3];
    bool mode_set;              /* byte reads at 0 stop returning the EDID */
    /* cursor upload: see ati_r300_ndrv_write() */
    uint32_t cur_size, cur_hot, cur_count, cur_show;
    int32_t cur_x, cur_y;
    uint32_t cur_pixels[ATI_R300_CURSOR_SIZE * ATI_R300_CURSOR_SIZE];
} ATIR300Vbe;

typedef struct ATIR300HostData {
    bool active;
    uint32_t dst_off, dst_pitch, bpp;       /* bpp in bytes */
    int x, y, width, height;                /* destination */
    int col, row;                           /* progress */
    int clip[4];                            /* x0, y0, x1, y1, inclusive */
    uint32_t gmc, fg, bg, write_mask, swap;
    bool big_endian;
} ATIR300HostData;

typedef struct ATIR3002D {
    uint32_t src_off, src_pitch, dst_off, dst_pitch;    /* bytes */
    uint32_t default_off, default_pitch;
    uint32_t gmc;
    int32_t src_x, src_y, dst_x, dst_y;
    uint32_t width, height;
    bool host_big_endian;
    ATIR300HostData host;
} ATIR3002D;

struct ATIR300State {
    PCIDevice parent_obj;

    /* properties */
    uint32_t vram_mb;
    char *renderer_name;
    bool agp;

    /*
     * BAR 0 is two apertures of half of the memory each. The second one shows
     * either the second half or the first one again. An aperture that swaps
     * bytes is covered by an I/O region.
     */
    MemoryRegion vram;          /* and ATI_R300_SCRATCH_SIZE behind it */
    MemoryRegion bar;
    MemoryRegion aper[2], swap_io[2];
    MemoryRegion mmio, io;
    uint8_t *vram_ptr;
    uint32_t vram_size;
    uint32_t aper_size;
    uint32_t aper1_base;
    bool surfaces_live;

    QemuMutex lock;
    unsigned waiters;           /* threads that want the lock */
    unsigned bql_work;
    QEMUBH *bh;

    /* registers; @r3.regs is the register file */
    R300State r3;
    uint32_t pll[64], mc_ind[256];
    uint32_t cp_ucode[256][2];
    uint32_t cp_ucode_waddr, cp_ucode_raddr;
    uint32_t int_status;        /* atomic */
    uint32_t palette[256];
    uint32_t palette_wr, palette_rd;
    ATIR300Vbe vbe;

    /* command processor */
    QemuThread cp_thread;
    QemuEvent cp_event;         /* there may be work */
    bool cp_exit, cp_paused;
    bool cp_running;            /* atomic: executing, or about to */
    uint32_t cp_rptr, cp_wptr;  /* atomic */
    uint32_t cp_stalled;        /* CP_RB_WPTR that ends within a packet */
    uint32_t cp_ib_addr, cp_ib_left;        /* the rest of an indirect buffer */
    bool cp_in_ib;              /* the packet comes from there */
    bool cp_in_packet;          /* registers are written by a packet */
    uint32_t cp_packets;        /* since the last write-back of the pointer */
    uint32_t *cp_packet;        /* ATI_R300_MAX_PACKET */
    struct {
        uint32_t addr, count;   /* card address and dwords; 0 if empty */
        uint32_t data[1024];
    } cp_fetch;
    uint32_t *pio_packet;       /* being assembled from register writes */
    uint32_t pio_count;

    struct {
        uint32_t addr;          /* page, or 1 */
        uint8_t data[ATI_R300_PAGE_SIZE];
    } *bus_cache;               /* ATI_R300_BUS_CACHE pages of small reads */

    AGPBridge *agp_bridge;

    ATIR3002D d2;
    uint8_t *line[2];           /* ATI_R300_LINE_SIZE bytes each */

    /* 3D */
    const R300RendererOps *ops;
    R300Renderer *renderer;
    bool render_pending;
    struct {
        uint32_t lo, hi;
    } rendered[16];             /* what the pending draws write */
    unsigned num_rendered;
    uint32_t idx_vf;            /* a draw waits for its INDX_BUFFER, or ... */
    uint32_t idx_buffer[2];     /* ... the buffer for its draw */
    bool idx_buffer_valid;
    bool zpass_active;
    uint32_t zpass_count;       /* for migration; the renderer has the count */
    uint32_t budget;            /* see ati_r300_spend() */
    uint32_t zbuffer_off, zbuffer_rows;     /* extent of the last one drawn */
    /* render targets in bus memory, colour and depth, during a draw */
    struct {
        uint32_t addr, off, size;           /* size 0: not in use */
        unsigned swap;
    } staged[2];

    /*
     * Changes to video memory: page_gen says when a page last changed, for
     * the copies the renderer makes of textures; disp_dirty is what has
     * changed since the display last looked.
     */
    uint32_t *page_gen;                     /* atomic */
    uint32_t gen;                           /* atomic */
    unsigned long *disp_dirty;              /* atomic */
    bool direct;                /* an aperture maps video memory directly */
    bool harvest;               /* the CPU may have written textures */
    QemuEvent harvested;

    /* display; BQL */
    QemuConsole *con;
    I2CBus *i2c_bus;
    bitbang_i2c_interface ddc;
    int ddc_sda;
    I2CDDCState *edid;
    struct {
        uint32_t off, pitch, width, height, bpp;
    } mode;
    bool native_scanout;
    bool full_update;           /* atomic */
    int gl_block;
    QEMUTimer *vblank;
    VMChangeStateEntry *vmstate;
};

/* ---- ati_r300.c ---- */

void ati_r300_lock(ATIR300State *s);
void ati_r300_unlock(ATIR300State *s);
void ati_r300_reg_write(ATIR300State *s, uint32_t reg, uint32_t val);
/* The contents of video memory changed (not by a pending draw). */
void ati_r300_vram_written(ATIR300State *s, uint32_t off, uint32_t len);
/* Look for writes of the guest CPU that went straight to video memory. BQL. */
void ati_r300_harvest(ATIR300State *s);

/* ---- ati_r300_cp.c ---- */

void ati_r300_cp_init(ATIR300State *s);
void ati_r300_cp_exit(ATIR300State *s);
void ati_r300_cp_reset(ATIR300State *s);
void ati_r300_cp_pause(ATIR300State *s, bool pause);
void ati_r300_cp_kick(ATIR300State *s);
void ati_r300_cp_start_ib(ATIR300State *s, uint32_t addr, uint32_t dwords);
void ati_r300_cp_pio(ATIR300State *s, uint32_t val);
void ati_r300_cp_scratch(ATIR300State *s, unsigned n);
void ati_r300_cp_dma(ATIR300State *s);
bool ati_r300_spend(ATIR300State *s, uint32_t pixels);
void ati_r300_zpass_start(ATIR300State *s, uint32_t val);
void ati_r300_zpass_store(ATIR300State *s, uint32_t addr);
/* Dwords of the packet with this header, itself included. */
uint32_t ati_r300_packet_size(uint32_t header);
/* Wait until everything that has been drawn is in video memory. */
void ati_r300_finish(ATIR300State *s);

/* Card addresses. False if some of it is not mapped. */
bool ati_r300_to_vram(ATIR300State *s, uint32_t addr, uint32_t *off,
                      uint32_t *avail);
bool ati_r300_mc_read(ATIR300State *s, uint32_t addr, void *dst, uint32_t len);
bool ati_r300_mc_write(ATIR300State *s, uint32_t addr, const void *src,
                       uint32_t len);
/* Swap the bytes of a row that starts at card address addr. */
void ati_r300_swap_row(uint8_t *p, uint32_t addr, uint32_t len, unsigned mode);

/* ---- ati_r300_2d.c ---- */

bool ati_r300_2d_reg_write(ATIR300State *s, uint32_t reg, uint32_t val);
bool ati_r300_2d_reg_read(ATIR300State *s, uint32_t reg, uint32_t *val);
/* True if the packet is one for the 2D engine. */
bool ati_r300_2d_packet(ATIR300State *s, unsigned op, const uint32_t *d,
                        uint32_t n);
void ati_r300_2d_reset(ATIR300State *s);
bool ati_r300_2d_valid(ATIR300State *s);

#endif
