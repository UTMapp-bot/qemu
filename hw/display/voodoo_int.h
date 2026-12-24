/*
 * 3dfx Voodoo Graphics (SST-1) and Voodoo2 emulation: internal definitions
 *
 * The register layout and the behaviour of the pixel pipeline follow the
 * Voodoo model of MAME, Copyright Aaron Giles, which is distributed under
 * the BSD-3-Clause license (see voodoo_raster.c for its text).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DISPLAY_VOODOO_INT_H
#define HW_DISPLAY_VOODOO_INT_H

#include "qemu/atomic.h"
#include "qemu/bitops.h"
#include "qemu/thread.h"
#include "qemu/timer.h"
#include "hw/pci/pci_device.h"
#include "ui/console.h"
#include "qom/object.h"

/* Register numbers: byte offset in the register window / 4 */
enum {
    R_STATUS            = 0x000 / 4,
    R_INTR_CTRL         = 0x004 / 4,
    R_VERTEX_AX         = 0x008 / 4,
    R_VERTEX_AY         = 0x00c / 4,
    R_VERTEX_BX         = 0x010 / 4,
    R_VERTEX_BY         = 0x014 / 4,
    R_VERTEX_CX         = 0x018 / 4,
    R_VERTEX_CY         = 0x01c / 4,
    R_START_R           = 0x020 / 4,
    R_START_G           = 0x024 / 4,
    R_START_B           = 0x028 / 4,
    R_START_Z           = 0x02c / 4,
    R_START_A           = 0x030 / 4,
    R_START_S           = 0x034 / 4,
    R_START_T           = 0x038 / 4,
    R_START_W           = 0x03c / 4,
    R_DRDX              = 0x040 / 4,
    R_DGDX              = 0x044 / 4,
    R_DBDX              = 0x048 / 4,
    R_DZDX              = 0x04c / 4,
    R_DADX              = 0x050 / 4,
    R_DSDX              = 0x054 / 4,
    R_DTDX              = 0x058 / 4,
    R_DWDX              = 0x05c / 4,
    R_DRDY              = 0x060 / 4,
    R_DGDY              = 0x064 / 4,
    R_DBDY              = 0x068 / 4,
    R_DZDY              = 0x06c / 4,
    R_DADY              = 0x070 / 4,
    R_DSDY              = 0x074 / 4,
    R_DTDY              = 0x078 / 4,
    R_DWDY              = 0x07c / 4,
    R_TRIANGLE_CMD      = 0x080 / 4,
    R_FVERTEX_AX        = 0x088 / 4,
    R_FVERTEX_CY        = 0x09c / 4,
    R_FSTART_R          = 0x0a0 / 4,
    R_FDWDY             = 0x0fc / 4,
    R_FTRIANGLE_CMD     = 0x100 / 4,
    R_FBZ_COLOR_PATH    = 0x104 / 4,
    R_FOG_MODE          = 0x108 / 4,
    R_ALPHA_MODE        = 0x10c / 4,
    R_FBZ_MODE          = 0x110 / 4,
    R_LFB_MODE          = 0x114 / 4,
    R_CLIP_LEFT_RIGHT   = 0x118 / 4,
    R_CLIP_LOWY_HIGHY   = 0x11c / 4,
    R_NOP_CMD           = 0x120 / 4,
    R_FASTFILL_CMD      = 0x124 / 4,
    R_SWAPBUFFER_CMD    = 0x128 / 4,
    R_FOG_COLOR         = 0x12c / 4,
    R_ZA_COLOR          = 0x130 / 4,
    R_CHROMA_KEY        = 0x134 / 4,
    R_CHROMA_RANGE      = 0x138 / 4,
    R_USER_INTR_CMD     = 0x13c / 4,
    R_STIPPLE           = 0x140 / 4,
    R_COLOR0            = 0x144 / 4,
    R_COLOR1            = 0x148 / 4,
    R_FBI_PIXELS_IN     = 0x14c / 4,
    R_FBI_CHROMA_FAIL   = 0x150 / 4,
    R_FBI_ZFUNC_FAIL    = 0x154 / 4,
    R_FBI_AFUNC_FAIL    = 0x158 / 4,
    R_FBI_PIXELS_OUT    = 0x15c / 4,
    R_FOG_TABLE         = 0x160 / 4,
    R_CMDFIFO_BASE      = 0x1e0 / 4,
    R_CMDFIFO_BUMP      = 0x1e4 / 4,
    R_CMDFIFO_RDPTR     = 0x1e8 / 4,
    R_CMDFIFO_AMIN      = 0x1ec / 4,
    R_CMDFIFO_AMAX      = 0x1f0 / 4,
    R_CMDFIFO_DEPTH     = 0x1f4 / 4,
    R_CMDFIFO_HOLES     = 0x1f8 / 4,
    R_FBI_INIT4         = 0x200 / 4,
    R_VRETRACE          = 0x204 / 4,
    R_BACK_PORCH        = 0x208 / 4,
    R_VIDEO_DIMENSIONS  = 0x20c / 4,
    R_FBI_INIT0         = 0x210 / 4,
    R_FBI_INIT1         = 0x214 / 4,
    R_FBI_INIT2         = 0x218 / 4,
    R_FBI_INIT3         = 0x21c / 4,
    R_HSYNC             = 0x220 / 4,
    R_VSYNC             = 0x224 / 4,
    R_CLUT_DATA         = 0x228 / 4,
    R_DAC_DATA          = 0x22c / 4,
    R_MAX_RGB_DELTA     = 0x230 / 4,
    R_HV_RETRACE        = 0x240 / 4,
    R_FBI_INIT5         = 0x244 / 4,
    R_FBI_INIT6         = 0x248 / 4,
    R_FBI_INIT7         = 0x24c / 4,
    R_FBI_SWAP_HISTORY  = 0x258 / 4,
    R_FBI_TRIANGLES_OUT = 0x25c / 4,
    R_S_SETUP_MODE      = 0x260 / 4,
    R_S_VX              = 0x264 / 4,
    R_S_VY              = 0x268 / 4,
    R_S_ARGB            = 0x26c / 4,
    R_S_RED             = 0x270 / 4,
    R_S_GREEN           = 0x274 / 4,
    R_S_BLUE            = 0x278 / 4,
    R_S_ALPHA           = 0x27c / 4,
    R_S_VZ              = 0x280 / 4,
    R_S_WB              = 0x284 / 4,
    R_S_WTMU0           = 0x288 / 4,
    R_S_S_W0            = 0x28c / 4,
    R_S_T_W0            = 0x290 / 4,
    R_S_WTMU1           = 0x294 / 4,
    R_S_S_W1            = 0x298 / 4,
    R_S_T_W1            = 0x29c / 4,
    R_S_DRAW_TRI_CMD    = 0x2a0 / 4,
    R_S_BEGIN_TRI_CMD   = 0x2a4 / 4,
    R_BLT_SRC_BASE      = 0x2c0 / 4,
    R_BLT_DST_BASE      = 0x2c4 / 4,
    R_BLT_XY_STRIDES    = 0x2c8 / 4,
    R_BLT_SRC_CHROMA    = 0x2cc / 4,
    R_BLT_DST_CHROMA    = 0x2d0 / 4,
    R_BLT_CLIP_X        = 0x2d4 / 4,
    R_BLT_CLIP_Y        = 0x2d8 / 4,
    R_BLT_SRC_XY        = 0x2e0 / 4,
    R_BLT_DST_XY        = 0x2e4 / 4,
    R_BLT_SIZE          = 0x2e8 / 4,
    R_BLT_ROP           = 0x2ec / 4,
    R_BLT_COLOR         = 0x2f0 / 4,
    R_BLT_COMMAND       = 0x2f8 / 4,
    R_BLT_DATA          = 0x2fc / 4,
    R_TEXTURE_MODE      = 0x300 / 4,
    R_TLOD              = 0x304 / 4,
    R_TDETAIL           = 0x308 / 4,
    R_TEX_BASE_ADDR     = 0x30c / 4,
    R_TEX_BASE_ADDR_3_8 = 0x318 / 4,
    R_TREX_INIT0        = 0x31c / 4,
    R_TREX_INIT1        = 0x320 / 4,
    R_NCC_TABLE         = 0x324 / 4,
    R_NCC_TABLE_END     = 0x380 / 4,
};

/* fbzColorPath */
#define CP_RGB_SELECT(v)        extract32(v, 0, 2)
#define CP_A_SELECT(v)          extract32(v, 2, 2)
#define CP_LOCAL_SELECT         BIT(4)
#define CP_A_LOCAL_SELECT(v)    extract32(v, 5, 2)
#define CP_LOCAL_OVERRIDE       BIT(7)
#define CP_COMBINE_SHIFT        8
#define CP_SUBPIXEL_ADJUST      BIT(26)
#define CP_TEXTURE_ENABLE       BIT(27)
#define CP_RGBZW_CLAMP          BIT(28)

/* fogMode */
#define FOG_ENABLE              BIT(0)
#define FOG_ADD                 BIT(1)
#define FOG_MULT                BIT(2)
#define FOG_SOURCE(v)           extract32(v, 3, 2)
#define FOG_CONSTANT            BIT(5)
#define FOG_DITHER              BIT(6)
#define FOG_ZONES               BIT(7)

/* alphaMode */
#define ALPHA_TEST              BIT(0)
#define ALPHA_FUNC(v)           extract32(v, 1, 3)
#define ALPHA_BLEND             BIT(4)
#define ALPHA_SRC_RGB(v)        extract32(v, 8, 4)
#define ALPHA_DST_RGB(v)        extract32(v, 12, 4)
#define ALPHA_SRC_A(v)          extract32(v, 16, 4)
#define ALPHA_DST_A(v)          extract32(v, 20, 4)
#define ALPHA_REF(v)            extract32(v, 24, 8)

/* fbzMode */
#define FBZ_CLIPPING            BIT(0)
#define FBZ_CHROMAKEY           BIT(1)
#define FBZ_STIPPLE             BIT(2)
#define FBZ_WBUFFER             BIT(3)
#define FBZ_DEPTH_TEST          BIT(4)
#define FBZ_DEPTH_FUNC(v)       extract32(v, 5, 3)
#define FBZ_DITHER              BIT(8)
#define FBZ_RGB_WRITE           BIT(9)
#define FBZ_AUX_WRITE           BIT(10)
#define FBZ_DITHER_2X2          BIT(11)
#define FBZ_STIPPLE_PATTERN     BIT(12)
#define FBZ_ALPHA_MASK          BIT(13)
#define FBZ_DRAW_BUFFER(v)      extract32(v, 14, 2)
#define FBZ_DEPTH_BIAS          BIT(16)
#define FBZ_Y_ORIGIN            BIT(17)
#define FBZ_ALPHA_PLANES        BIT(18)
#define FBZ_DITHER_SUBTRACT     BIT(19)
#define FBZ_DEPTH_SOURCE        BIT(20)
#define FBZ_DEPTH_FLOAT         BIT(21)

/* lfbMode */
#define LFB_FORMAT(v)           extract32(v, 0, 4)
#define LFB_WRITE_BUFFER(v)     extract32(v, 4, 2)
#define LFB_READ_BUFFER(v)      extract32(v, 6, 2)
#define LFB_PIPELINE            BIT(8)
#define LFB_LANES(v)            extract32(v, 9, 2)
#define LFB_WORD_SWAP_WRITE     BIT(11)
#define LFB_BYTE_SWIZZLE_WRITE  BIT(12)
#define LFB_Y_ORIGIN            BIT(13)
#define LFB_W_SELECT            BIT(14)
#define LFB_WORD_SWAP_READ      BIT(15)
#define LFB_BYTE_SWIZZLE_READ   BIT(16)

/* textureMode */
#define TEX_PERSPECTIVE         BIT(0)
#define TEX_MIN_FILTER          BIT(1)
#define TEX_MAG_FILTER          BIT(2)
#define TEX_CLAMP_NEG_W         BIT(3)
#define TEX_LOD_DITHER          BIT(4)
#define TEX_NCC_SELECT          BIT(5)
#define TEX_CLAMP_S             BIT(6)
#define TEX_CLAMP_T             BIT(7)
#define TEX_FORMAT(v)           extract32(v, 8, 4)
#define TEX_COMBINE_SHIFT       12
#define TEX_TRILINEAR           BIT(30)
#define TEX_SEQ_8_DOWNLOAD      BIT(31)

/* tLOD */
#define TLOD_ODD                BIT(18)
#define TLOD_TSPLIT             BIT(19)
#define TLOD_S_IS_WIDER         BIT(20)
#define TLOD_MULTI_BASE         BIT(24)
#define TLOD_DATA_SWIZZLE       BIT(25)
#define TLOD_DATA_SWAP          BIT(26)

/* trexInit1 */
#define TREX_SEND_CONFIG        BIT(18)
#define TREX_CONFIG_SELECT(v)   extract32(v, 23, 3)

/* fbiInit0 */
#define INIT0_VGA_PASS_OFF      BIT(0)
#define INIT0_GRAPHICS_RESET    BIT(1)
#define INIT0_FIFO_RESET        BIT(2)
#define INIT0_SWIZZLE_REGS      BIT(3)

/* fbiInit1 */
#define INIT1_SLI_DETECT        BIT(2)
#define INIT1_VIDEO_RESET       BIT(8)
#define INIT1_SOFTWARE_BLANK    BIT(12)
#define INIT1_24BPP             BIT(22)

/* fbiInit2 */
#define INIT2_TRIPLE_BUFFER     BIT(4)

/* fbiInit3 */
#define INIT3_REMAP_TRIANGLE    BIT(0)
#define INIT3_DISABLE_TMUS      BIT(6)

/* fbiInit7 */
#define INIT7_CMDFIFO_ENABLE    BIT(8)
#define INIT7_CMDFIFO_NO_HOLES  BIT(10)

/* PCI configuration space */
#define VOODOO_PCI_INIT_ENABLE  0x40
#define VOODOO_PCI_SNOOP0       0x44
#define VOODOO_PCI_SNOOP1       0x48
#define VOODOO_PCI_CFG_STATUS   0x4c
#define VOODOO_PCI_SCRATCH      0x50
#define VOODOO_PCI_SIPROCESS    0x54
#define INIT_EN_HW_INIT         BIT(0)
#define INIT_EN_PCI_FIFO        BIT(1)
#define INIT_EN_REMAP_DAC       BIT(2)

/* intrCtrl */
#define INTR_VSYNC_RISING_EN    BIT(2)
#define INTR_VSYNC_FALLING_EN   BIT(3)
#define INTR_USER_EN            BIT(5)
#define INTR_VSYNC_RISING       BIT(8)
#define INTR_VSYNC_FALLING      BIT(9)
#define INTR_USER               BIT(11)
#define INTR_USER_TAG_SHIFT     12
#define INTR_PIN                BIT(31)

/* A linear frame buffer row is always 1024 pixels in the PCI aperture */
#define VOODOO_LFB_ROW_BITS     10
#define VOODOO_MAX_LINES        1024
/* Vertices are 12.4 numbers, clip limits have up to 12 bits */
#define VOODOO_MAX_Y            4096

#define VOODOO_FIFO_ENTRIES     65536
#define VOODOO_PRIMS            512
#define VOODOO_LUTS             64
#define VOODOO_MAX_RASTER       8
#define VOODOO_NO_BUFFER        UINT32_MAX

typedef int32_t VoodooVec __attribute__((vector_size(16)));

/* Order of the components in a VoodooVec */
enum { V_B, V_G, V_R, V_A };

/*
 * One "color combine unit".  The FBI and the TMUs have the same one, only
 * the selectable factors differ.
 */
typedef struct VoodooCombine {
    VoodooVec other_mask;
    VoodooVec sub_mask;
    VoodooVec reverse;
    VoodooVec add_local;
    VoodooVec add_alpha;
    VoodooVec invert;
    uint8_t rgb_factor;
    uint8_t a_factor;
} VoodooCombine;

/* What the rasterizer needs to know about the texture of one TMU */
typedef struct VoodooTexture {
    VoodooCombine combine;
    const uint8_t *ram;
    const uint32_t *lut;
    uint32_t ram_mask;
    uint32_t lod_offset[9];
    uint32_t mode;
    int32_t lod_min;
    int32_t lod_max;
    int32_t lod_bias;
    int32_t detail_max;
    int32_t detail_bias;
    uint16_t lod_mask;
    uint8_t w_mask;
    uint8_t h_mask;
    uint8_t detail_scale;
    uint8_t format;
} VoodooTexture;

/* Iterated texture coordinates, all with 32 fractional bits */
typedef struct VoodooTexCoords {
    int64_t s, t, w;
    int64_t dsdx, dtdx, dwdx;
    int64_t dsdy, dtdy, dwdy;
} VoodooTexCoords;

typedef enum VoodooPrimType {
    VOODOO_PRIM_TRIANGLE,
    VOODOO_PRIM_FILL,
} VoodooPrimType;

/*
 * A primitive with a copy of all the state it depends on, except for texture
 * and frame buffer memory: whoever changes that waits for the raster threads.
 */
typedef struct VoodooPrim {
    VoodooTexture tex[2];
    VoodooTexCoords coords[2];
    int32_t lod_base[2];
    VoodooCombine combine;
    VoodooVec color0;
    VoodooVec color1;
    VoodooVec fog_color;
    VoodooPrimType type;

    /* Lines in the buffer (after the Y origin was applied), end exclusive */
    int32_t line_start, line_end;
    int32_t clip_left, clip_right;
    int32_t y_origin;           /* line = y_origin - y if FBZ_Y_ORIGIN */
    int32_t vx[3], vy[3];       /* 12.4, sorted by Y */

    bool to_front;              /* draws to what is being displayed */
    uint32_t dest;              /* pixel offsets into the frame buffer */
    uint32_t aux;
    uint32_t row_pixels;

    uint32_t color_path;
    uint32_t fbz_mode;
    uint32_t alpha_mode;
    uint32_t fog_mode;
    uint32_t chroma_key;
    uint32_t chroma_range;
    uint32_t za_color;
    uint32_t stipple;
    uint32_t features;
    uint32_t tmu_config;
    uint8_t bilinear_mask;
    uint8_t fog_delta_mask;
    uint8_t fog_blend[64];
    uint8_t fog_delta[64];

    int32_t ax, ay;             /* integer part of vertex A */
    int32_t r, g, b, a, z;
    int32_t drdx, dgdx, dbdx, dadx, dzdx;
    int32_t drdy, dgdy, dbdy, dady, dzdy;
    int64_t w, dwdx, dwdy;

    uint16_t fill_color[4][4];  /* VOODOO_PRIM_FILL */
    uint16_t fill_aux;
} VoodooPrim;

typedef struct VoodooStats {
    uint32_t pixels_in;
    uint32_t chroma_fail;
    uint32_t zfunc_fail;
    uint32_t afunc_fail;
    uint32_t pixels_out;
} VoodooStats;

typedef struct VoodooTmu {
    VoodooTexCoords coords;
    uint32_t mode;
    uint32_t lod;
    uint32_t detail;
    uint32_t base[4];
    uint32_t init[2];
    uint32_t ncc[2][12];
    uint32_t palette[2][256];   /* opaque RGB; ARGB 6666 (Voodoo2) */
    uint8_t *ram;
    uint32_t ram_size;

    /* derived from the above */
    VoodooTexture tex;
    bool tex_dirty;
    uint8_t lut_dirty;          /* bit 0-1: palettes, bit 2-3: NCC tables */
    int lut_slot[4];
} VoodooTmu;

/* A vertex of the Voodoo2 setup engine */
typedef struct VoodooVertex {
    float x, y;
    float a, r, g, b;
    float z, wb;
    float w0, s0, t0;
    float w1, s1, t1;
} VoodooVertex;

#define VOODOO_VERTEX_WORDS (3 * sizeof(VoodooVertex) / sizeof(uint32_t))

typedef struct VoodooCmd {
    uint32_t addr;
    uint32_t data;
} VoodooCmd;

/*
 * For a thread that polls for some time and then sleeps until another one has
 * work for it.  Waking up a thread that is not asleep costs next to nothing.
 */
typedef struct VoodooSleeper {
    QemuEvent event;
    bool asleep;
} VoodooSleeper;

/* The caller checks for work once more after this, and then sleeps or not */
static inline void voodoo_sleep_prepare(VoodooSleeper *z)
{
    qemu_event_reset(&z->event);
    qatomic_set(&z->asleep, true);
    /* Pairs with voodoo_wake(): one of the two sees what the other wrote */
    smp_mb();
}

static inline void voodoo_sleep(VoodooSleeper *z)
{
    qemu_event_wait(&z->event);
}

static inline void voodoo_sleep_done(VoodooSleeper *z)
{
    qatomic_set(&z->asleep, false);
}

static inline void voodoo_wake(VoodooSleeper *z)
{
    /* The caller has published the work.  Pairs with voodoo_sleep_prepare(). */
    smp_mb();
    if (qatomic_read(&z->asleep)) {
        qemu_event_set(&z->event);
    }
}

typedef struct VoodooRaster {
    QemuThread thread;
    VoodooSleeper sleeper;
    struct VoodooState *s;
    VoodooStats stats;
    unsigned index;
    uint64_t done;              /* number of primitives completed */
} QEMU_ALIGNED(64) VoodooRaster;

/* What the display code shows, protected by VoodooState::disp_lock */
typedef struct VoodooScanout {
    uint32_t offset;            /* in pixels */
    uint32_t row_pixels;
    uint32_t width;
    uint32_t height;
    bool blank;
    uint32_t r[32], g[64], b[32];
} VoodooScanout;

#define TYPE_VOODOO_BASE "voodoo-base"
#define TYPE_VOODOO1     "voodoo"
#define TYPE_VOODOO2     "voodoo2"
OBJECT_DECLARE_SIMPLE_TYPE(VoodooState, VOODOO_BASE)

struct VoodooState {
    PCIDevice pci;
    MemoryRegion mmio;

    /* properties */
    uint32_t fb_mb;
    uint32_t tmu_mb;
    uint32_t num_tmus;
    uint32_t num_raster;
    bool vga_pass;
    bool is_v2;

    /*
     * Graphics state.  It belongs to the FIFO thread.  Others may only touch
     * it after voodoo_sync(), while they hold io_lock.
     */
    uint32_t reg[256];
    int64_t w, dwdx, dwdy;
    VoodooTmu tmu[2];
    uint8_t fog_blend[64];
    uint8_t fog_delta[64];
    uint32_t clut[33];
    uint16_t *fb;
    uint32_t fb_pixels;
    uint32_t chip_mask;

    uint32_t rgb_offset[3];     /* in pixels */
    uint32_t aux_offset;
    uint32_t row_pixels;
    uint32_t front, back;

    /* RAMDAC (ICS5342) */
    uint8_t dac_reg[8];
    uint8_t dac_pll[16][2];
    uint8_t dac_wr_phase, dac_rd_phase;
    uint8_t dac_result;

    /* Voodoo2 setup engine, command FIFO and blitter */
    union {
        VoodooVertex vert[3];
        uint32_t vert_words[VOODOO_VERTEX_WORDS];
    };
    uint32_t num_verts;
    uint32_t cmdfifo_base, cmdfifo_end;
    uint32_t cmdfifo_rdptr;     /* in words, read by the vCPUs */
    uint32_t cmdfifo_amin, cmdfifo_amax;
    uint32_t cmdfifo_depth;     /* read by the vCPUs */
    uint32_t cmdfifo_holes;     /* read by the vCPUs */
    uint32_t blt_x, blt_y;
    bool blt_active;

    /* Interrupts, protected by the BQL */
    uint32_t intr_ctrl;
    QEMUTimer *irq_timer;
    QEMUBH *user_irq_bh;
    uint32_t user_irq_tag;
    bool irq_falling;

    /* Written with the BQL, read without: atomic */
    uint32_t init_enable;

    /* Command queue: vCPUs (serialized by io_lock) to FIFO thread */
    QemuMutex io_lock;
    VoodooCmd *fifo;
    uint32_t fifo_head QEMU_ALIGNED(64);
    uint32_t fifo_tail QEMU_ALIGNED(64);
    uint32_t swaps_queued, swaps_done;
    QemuThread fifo_thread;
    VoodooSleeper fifo_sleeper;
    bool quit;
    bool threads_running;

    /* voodoo_sync() */
    QemuMutex sync_lock;
    QemuCond sync_cond;
    bool sync_waiting;
    bool abort;                 /* drop everything that is queued */

    /* Buffer swaps */
    QemuMutex swap_lock;
    QemuCond swap_cond;
    QEMUTimer *swap_timer;
    bool force_swap;            /* atomic, as is the next one */
    bool swap_waiting;
    int64_t frame_ns;           /* atomic, as are the next two */
    uint32_t total_lines;
    uint32_t blank_lines;
    int64_t last_swap_frame;

    /* Primitives: FIFO thread to raster threads */
    VoodooPrim *prims;
    uint64_t prim_head;         /* number of primitives queued */
    VoodooRaster raster[VOODOO_MAX_RASTER];
    VoodooSleeper raster_waiter;    /* the FIFO thread or a vCPU */
    uint32_t (*luts)[256];
    uint64_t lut_used[VOODOO_LUTS];
    uint32_t lut_next;

    /* Display */
    QemuMutex disp_lock;
    VoodooScanout scanout;
    bool disp_dirty;            /* atomic */
    bool want_display;          /* atomic */
    QEMUBH *disp_bh;
    QemuConsole *con;           /* the console we draw to at the moment */
    QemuConsole *own_con;
    const GraphicHwOps *vga_ops;
    void *vga_opaque;
    uint32_t surface_width, surface_height;
    bool full_update;
};

/* voodoo.c */
uint32_t voodoo_y_origin(const VoodooState *s);
uint32_t voodoo_draw_buffer(const VoodooState *s, unsigned select);
void voodoo_front_changed(VoodooState *s);

/* voodoo_raster.c */
void voodoo_raster_start(VoodooState *s);
void voodoo_raster_stop(VoodooState *s);
bool voodoo_raster_idle(const VoodooState *s);
void voodoo_raster_wait(VoodooState *s);
void voodoo_raster_collect_stats(VoodooState *s, bool discard);
void voodoo_draw_triangle(VoodooState *s);
void voodoo_fastfill(VoodooState *s);
void voodoo_texture_write(VoodooState *s, uint32_t offset, uint32_t data);
void voodoo_palette_write(VoodooTmu *tmu, unsigned index, uint32_t data);
void voodoo_lfb_write(VoodooState *s, uint32_t offset, uint32_t data,
                      uint32_t mask);
uint32_t voodoo_lfb_read(VoodooState *s, uint32_t offset);
uint16_t voodoo_dither_pixel(uint32_t rgb, uint32_t fbz_mode, int x, int y);

/* voodoo2.c */
void voodoo2_begin_triangle(VoodooState *s);
void voodoo2_draw_triangle(VoodooState *s);
void voodoo2_cmdfifo_write(VoodooState *s, uint32_t addr, uint32_t data);
void voodoo2_cmdfifo_bump(VoodooState *s, uint32_t words);
void voodoo2_blit_start(VoodooState *s);
void voodoo2_blit_data(VoodooState *s, uint32_t data);
void voodoo_reg_write(VoodooState *s, unsigned chips, unsigned reg,
                      uint32_t data);

/*
 * Conversions of numbers from the guest: truncate, and saturate instead of
 * relying on what the host does with values that do not fit.
 */
static inline int32_t voodoo_f2i32(double v)
{
    if (likely(v > -2147483648.0 && v < 2147483648.0)) {
        return (int32_t)v;
    }
    return v > 0 ? INT32_MAX : INT32_MIN;
}

static inline int64_t voodoo_f2i64(double v)
{
    if (likely(v > -9223372036854775808.0 && v < 9223372036854775808.0)) {
        return (int64_t)v;
    }
    return v > 0 ? INT64_MAX : INT64_MIN;
}

#endif /* HW_DISPLAY_VOODOO_INT_H */
