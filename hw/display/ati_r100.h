/*
 * QEMU ATI Radeon R100 emulation: state which only this model has
 *
 * Copyright (c) 2026 RetroBoot contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef ATI_R100_H
#define ATI_R100_H

#include "ati_int.h"
#include "ati_r100_3d.h"

#define ATI_REGS_SIZE 0x4000

/* A type 0 or 3 packet: the header and up to 0x4000 dwords */
#define ATI_CP_PACKET_DWORDS (1 + 0x4000)

typedef enum ATIMemType {
    ATI_MEM_NONE,
    ATI_MEM_VRAM,
    ATI_MEM_BUS,
} ATIMemType;

typedef struct ATICPQueue {
    uint32_t buf[2 * ATI_CP_PACKET_DWORDS];
    unsigned int len;
} ATICPQueue;

typedef struct ATICPState {
    /* the packet that is being executed */
    uint32_t packet[ATI_CP_PACKET_DWORDS];
    unsigned int packet_len;    /* dwords including the header, 0 if none */
    unsigned int packet_pos;    /* next dword to handle */

    uint32_t rptr;
    uint32_t ib_addr;
    uint32_t ib_len;            /* dwords left */
    ATICPQueue pio[2];

    bool running;
    int64_t deadline;           /* when to let the rest of QEMU run */
    QEMUTimer *timer;           /* goes on after that */

    uint8_t me_addr;
    struct {
        uint32_t hi, lo;
    } me_ram[256];
} ATICPState;

/* A HOST_DATA blit, whose source the guest writes to registers */
typedef struct ATIR100HostData {
    bool active;
    uint8_t buf[64 * KiB];
    uint32_t len;               /* bytes in buf */
    uint32_t skip_bits;         /* of the first byte, already drawn */
    uint32_t flush_len;         /* draw when there are this many bytes */
    uint32_t row;
    uint64_t bits_left;         /* that the guest has not written yet */
    struct ATIR100Blit *blit;   /* the parameters when the blit started */
} ATIR100HostData;

typedef struct ATI3DState ATI3DState;

struct ATIR100State {
    /*
     * The last value that was written to each register. Drivers expect to read
     * it back from the many registers which have no function here.
     */
    uint32_t regs[ATI_REGS_SIZE / 4];
    uint32_t pll[64];
    MemoryRegion aper1;

    /*
     * The values of the guest for SRC_PITCH_OFFSET and DST_PITCH_OFFSET, while
     * DP_GUI_MASTER_CNTL selects the default ones.
     */
    uint32_t src_offset, src_pitch, src_tile;
    uint32_t dst_offset, dst_pitch, dst_tile;

    GraphicHwOps hw_ops;
    const GraphicHwOps *vga_ops;
    uint64_t mode_signature;
    int bpp;                    /* that the display shows, 0 in VGA modes */
    bool gamma_loaded;
    bool gamma_applied;
    bool flip_pending;          /* CRTC_OFFSET takes effect with the frame */

    ATICPState cp;
    ATIR100HostData host_data;
    ATI3DState *e3d;
    Error *migration_blocker;
};

/* ati_r100.c */
bool ati_r100_realize(ATIVGAState *s, Error **errp);
void ati_r100_reset(ATIVGAState *s);
void ati_r100_exit(ATIVGAState *s);
void ati_r100_vblank(ATIVGAState *s);
void ati_r100_cursor_define(ATIVGAState *s);
void ati_r100_reg_write(ATIVGAState *s, uint32_t addr, uint32_t data);
/*
 * How the CPU sees the VRAM at an offset: 0 as it is, 1 with the bytes of each
 * 16 bits swapped, 2 with those of each 32 bits, 3 with the 16 bit halves.
 * VRAM contains the bytes in the order that the CPU has written them in.
 */
unsigned int ati_r100_cpu_swap(ATIVGAState *s, uint32_t offset);
/* What the CRTC shows now, and after a page flip that is still pending */
void ati_r100_front(ATIVGAState *s, uint64_t *offset, uint64_t *len);
void ati_r100_next_front(ATIVGAState *s, uint64_t *offset, uint64_t *len);
void ati_r100_finish_flip(ATIVGAState *s);

/* ati_r100_cp.c */
ATIMemType ati_mem_translate(ATIVGAState *s, uint32_t addr, uint64_t *offset,
                             uint64_t *len);
uint32_t ati_mem_2d_addr(ATIVGAState *s, uint32_t addr);
bool ati_mem_vram(ATIVGAState *s, uint32_t addr, uint64_t len,
                  uint64_t *offset);
void ati_mem_read(ATIVGAState *s, uint32_t addr, void *buf, uint64_t len);
void ati_mem_write(ATIVGAState *s, uint32_t addr, const void *buf,
                   uint64_t len);
void ati_cp_init(ATIVGAState *s);
void ati_cp_reset(ATIVGAState *s);
void ati_cp_exit(ATIVGAState *s);
bool ati_cp_run(ATIVGAState *s);
bool ati_cp_out_of_time(ATIVGAState *s);
bool ati_cp_reg_write(ATIVGAState *s, uint32_t addr, uint32_t data);
bool ati_cp_reg_read(ATIVGAState *s, uint32_t addr, uint32_t *data);

/* ati_r100_2d.c */
void ati_r100_blt(ATIVGAState *s);
void ati_r100_host_data_write(ATIVGAState *s, uint32_t data, bool last);
void ati_r100_host_data_reset(ATIVGAState *s);
/*
 * Goes on with a packet from *pos and moves it behind what is done. Returns
 * false if there is something left for the next time.
 */
bool ati_r100_2d_packet(ATIVGAState *s, uint8_t op, const uint32_t *d,
                        unsigned int n, unsigned int *pos);

/* ati_r100_3d.c */
void ati_3d_init(ATIVGAState *s);
void ati_3d_exit(ATIVGAState *s);
void ati_3d_reset(ATIVGAState *s);
void ati_3d_packet(ATIVGAState *s, uint8_t op, const uint32_t *d,
                   unsigned int n);
void ati_3d_reg_write(ATIVGAState *s, uint32_t addr, uint32_t data);
/* The vCPU waits for the renderer and has released the BQL */
bool ati_3d_busy(ATIVGAState *s);
bool ati_3d_idle(ATIVGAState *s);
/* Get everything that was drawn into memory */
void ati_3d_sync(ATIVGAState *s);
/* Before a part of the memory is read or written */
void ati_3d_sync_range(ATIVGAState *s, uint32_t addr, uint64_t len,
                       bool write);
/*
 * The renderer returns frames in the background. Start to read those that have
 * changed, copy the ones that have arrived to VRAM, or wait for all of them.
 */
void ati_3d_read_frames(ATIVGAState *s);
void ati_3d_land(ATIVGAState *s);
void ati_3d_wait_frames(ATIVGAState *s);
/* Keep track of writes to VRAM, the display clears the dirty bits */
void ati_3d_before_display(ATIVGAState *s);
void ati_3d_after_display(ATIVGAState *s);
/* The contents of this part of VRAM are on their way */
bool ati_3d_pending(ATIVGAState *s, uint64_t offset, uint64_t len);
/* The display has changed to a mode with another format or size */
void ati_3d_forget_targets(ATIVGAState *s);
/*
 * Fill a rectangle in a buffer that is only used for 3D. Returns false if this
 * is not such a buffer. The pixel is in the byte order of the VRAM.
 */
bool ati_3d_fill(ATIVGAState *s, uint32_t addr, unsigned int stride,
                 unsigned int bypp, unsigned int x, unsigned int y,
                 unsigned int w, unsigned int h, uint32_t pixel);

#endif /* ATI_R100_H */
