/*
 * ATI R300 (Radeon 9500 to 9800) registers used by the device model
 *
 * Names and values follow the Linux radeon driver (radeon_reg.h, r300_reg.h)
 * and Mesa's r300_reg.h.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DISPLAY_R300_REGS_H
#define HW_DISPLAY_R300_REGS_H

/* ---- bus interface, memory controller ---- */
#define R_MM_INDEX                  0x0000
#define   MM_APER                   (1u << 31)
#define R_MM_DATA                   0x0004
#define R_CLOCK_CNTL_INDEX          0x0008
#define   PLL_WR_EN                 (1u << 7)
#define   PLL_ADDR_MASK             0x3f
#define R_CLOCK_CNTL_DATA           0x000c
#define   PLL_PPLL_REF_DIV          0x03    /* what CLOCK_CNTL_INDEX selects */
#define   PLL_M_SPLL_REF_FB_DIV     0x0a
#define   PLL_SCLK_CNTL             0x0d
#define   PLL_MCLK_CNTL             0x12
#define   PLL_P2PLL_REF_DIV         0x2b
#define R_GEN_INT_CNTL              0x0040
#define R_GEN_INT_STATUS            0x0044
#define   INT_CRTC_VBLANK           (1u << 0)
#define   INT_CRTC2_VBLANK          (1u << 9)
#define   INT_GUI_IDLE              (1u << 19)
#define   INT_SW                    (1u << 25)
#define   INT_SW_FIRE               (1u << 26)
#define R_CRTC_GEN_CNTL             0x0050
#define   CRTC_PIX_WIDTH_SHIFT      8
#define   CRTC_CUR_EN               (1u << 16)
#define   CRTC_CUR_MODE_SHIFT       20
#define   CRTC_EXT_DISP_EN          (1u << 24)
#define   CRTC_EN                   (1u << 25)
#define   CRTC_DISP_REQ_EN_B        (1u << 26)
#define R_CRTC_EXT_CNTL             0x0054
#define   CRTC_DISPLAY_DIS          (1u << 10)
#define R_DAC_CNTL                  0x0058
#define R_CRTC_STATUS               0x005c
#define   CRTC_VBLANK_CUR           (1u << 0)
#define   CRTC_VBLANK_SAVE          (1u << 1)
#define R_GPIO_VGA_DDC              0x0060
#define R_GPIO_DVI_DDC              0x0064
#define R_GPIO_MONID                0x0068
#define R_GPIO_CRT2_DDC             0x006c
#define R_PALETTE_INDEX             0x00b0
#define R_PALETTE_DATA              0x00b4
#define R_PALETTE_30_DATA           0x00b8
#define R_CONFIG_CNTL               0x00e0
#define R_RBBM_SOFT_RESET           0x00f0
#define   SOFT_RESET_CP             (1u << 0)
#define R_CONFIG_MEMSIZE            0x00f8
#define R_CONFIG_APER_0_BASE        0x0100
#define R_CONFIG_APER_1_BASE        0x0104
#define R_CONFIG_APER_SIZE          0x0108
#define R_CONFIG_REG_1_BASE         0x010c
#define R_CONFIG_REG_APER_SIZE      0x0110
#define R_HOST_PATH_CNTL            0x0130
#define   HDP_APER_CNTL             (1u << 23)
#define R_MEM_CNTL                  0x0140
#define R_MC_FB_LOCATION            0x0148
#define R_MC_AGP_LOCATION           0x014c
#define R_MC_STATUS                 0x0150
#define   R300_MC_IDLE              (1u << 4)
#define   RADEON_MC_IDLE            (1u << 2)
#define R_AGP_BASE                  0x0170
#define R_AIC_CNTL                  0x01d0
#define   PCIGART_TRANSLATE_EN      (1u << 0)
#define R_AIC_PT_BASE               0x01d8
#define R_AIC_LO_ADDR               0x01dc
#define R_AIC_HI_ADDR               0x01e0
#define R_MC_IND_INDEX              0x01f8
#define R_MC_IND_DATA               0x01fc
#define R_CRTC_H_TOTAL_DISP         0x0200
#define R_CRTC_V_TOTAL_DISP         0x0208
#define R_CRTC_VLINE_CRNT_VLINE     0x0210
#define R_CRTC_CRNT_FRAME           0x0214
#define R_CRTC_OFFSET               0x0224
#define   CRTC_OFFSET_MASK          0x07ffffff
#define R_CRTC_OFFSET_CNTL          0x0228
#define R_CRTC_PITCH                0x022c
#define R_DISPLAY_BASE_ADDR         0x023c
#define R_CUR_OFFSET                0x0260
#define   CUR_LOCK                  (1u << 31)
#define R_CUR_HORZ_VERT_POSN        0x0264
#define R_CUR_HORZ_VERT_OFF         0x0268
#define R_CUR_CLR0                  0x026c
#define R_CUR_CLR1                  0x0270
#define R_CRTC2_VLINE_CRNT_VLINE    0x0310
#define R_CRTC2_CRNT_FRAME          0x0314
#define R_CRTC2_GEN_CNTL            0x03f8
#define R_CRTC2_STATUS              0x03fc
#define R_AIC_PT_BASE_R300          0x0ab0
#define R_SURFACE_CNTL              0x0b00
#define   SURF_AP0_SWP_SHIFT        20      /* 2 bits: 16bpp, 32bpp */
#define   SURF_AP1_SWP_SHIFT        22
#define R_SURFACE0_LOWER_BOUND      0x0b04
#define R_SURFACE0_UPPER_BOUND      0x0b08
#define R_SURFACE0_INFO             0x0b0c
#define   SURFACE_STRIDE            0x10
#define   NUM_SURFACES              8
#define R_CONFIG_MIRROR             0x0f00  /* PCI configuration space */

/* ---- command processor ---- */
#define R_CP_RB_BASE                0x0700
#define R_CP_RB_CNTL                0x0704
#define   RB_BUFSZ_MASK             0x3f
#define   RB_BUF_SWAP_SHIFT         16
#define   RB_NO_UPDATE              (1u << 27)
#define   RB_RPTR_WR_ENA            (1u << 31)
#define R_CP_RB_RPTR_ADDR           0x070c
#define R_CP_RB_RPTR                0x0710
#define R_CP_RB_WPTR                0x0714
#define R_CP_RB_RPTR_WR             0x071c
#define R_CP_DMA_SRC                0x0720
#define R_CP_DMA_DST                0x0724
#define R_CP_DMA_CMD                0x0728
#define   CP_DMA_COUNT_MASK         0x001fffff
#define R_CP_IB_BASE                0x0738
#define R_CP_IB_BUFSZ               0x073c
#define   CP_IB_BUFSZ_MASK          0x007fffff
#define R_CP_CSQ_CNTL               0x0740
#define R_CP_CSQ_MODE               0x0744
#define R_SCRATCH_UMSK              0x0770
#define R_SCRATCH_ADDR              0x0774
#define R_CP_ME_CNTL                0x07d0
#define R_CP_ME_RAM_ADDR            0x07d4
#define R_CP_ME_RAM_RADDR           0x07d8
#define R_CP_ME_RAM_DATAH           0x07dc
#define R_CP_ME_RAM_DATAL           0x07e0
#define R_CP_STAT                   0x07c0
#define R_CP_CSQ_STAT               0x07f8
#define R_CP_CSQ2_STAT              0x07fc
#define R_RBBM_STATUS               0x0e40
#define   RBBM_FIFO_FREE            0x40
#define   RBBM_CP_CMDSTRM_BUSY      (1u << 16)
#define   RBBM_GUI_ACTIVE           (1u << 31)
#define R_CP_CSQ_APER               0x1000  /* PIO command FIFO */
#define R_CP_CSQ_APER_END           0x13ff

/* ---- 2D engine ---- */
#define R_DST_OFFSET                0x1404
#define R_DST_PITCH                 0x1408
#define R_DST_WIDTH                 0x140c
#define R_DST_HEIGHT                0x1410
#define R_SRC_X                     0x1414
#define R_SRC_Y                     0x1418
#define R_DST_X                     0x141c
#define R_DST_Y                     0x1420
#define R_SRC_PITCH_OFFSET          0x1428
#define R_DST_PITCH_OFFSET          0x142c
#define R_SRC_Y_X                   0x1434
#define R_DST_Y_X                   0x1438
#define R_DST_HEIGHT_WIDTH          0x143c
#define R_DP_GUI_MASTER_CNTL        0x146c
#define   GMC_SRC_PITCH_OFFSET_CNTL (1u << 0)
#define   GMC_DST_PITCH_OFFSET_CNTL (1u << 1)
#define   GMC_SRC_CLIPPING          (1u << 2)
#define   GMC_DST_CLIPPING          (1u << 3)
#define   GMC_BRUSH_DATATYPE(x)     (((x) >> 4) & 0xf)
#define   GMC_DST_DATATYPE(x)       (((x) >> 8) & 0xf)
#define   GMC_SRC_DATATYPE(x)       (((x) >> 12) & 3)
#define     SRC_MONO_FG_BG          0
#define     SRC_MONO_FG_LA          1
#define     SRC_COLOR               3
#define   GMC_BYTE_LSB_TO_MSB       (1u << 14)
#define   GMC_ROP3(x)               (((x) >> 16) & 0xff)
#define   GMC_SRC_SOURCE(x)         (((x) >> 24) & 7)
#define     SRC_SOURCE_MEMORY       2
#define     SRC_SOURCE_HOST_DATA    3
#define     SRC_SOURCE_HOST_BYTE    4
#define   GMC_WR_MSK_DIS            (1u << 30)
#define   GMC_LD_BRUSH_Y_X          (1u << 31)
#define R_BRUSH_Y_X                 0x1474
#define R_DP_BRUSH_BKGD_CLR         0x1478
#define R_DP_BRUSH_FRGD_CLR         0x147c
#define R_BRUSH_DATA0               0x1480
#define R_BRUSH_DATA63              0x157c
#define R_DST_WIDTH_X               0x1588
#define R_SRC_X_Y                   0x1590
#define R_DST_X_Y                   0x1594
#define R_DST_WIDTH_HEIGHT          0x1598
#define R_DST_HEIGHT_Y              0x15a0
#define R_SRC_OFFSET                0x15ac
#define R_SRC_PITCH                 0x15b0
#define R_GUI_DST_SWAP_CNTL         0x15d0  /* byte swap of bus-master writes */
#define R_GUI_SRC_SWAP_CNTL         0x15d4  /* byte swap of bus-master reads */
#define R_DP_SRC_FRGD_CLR           0x15d8
#define R_DP_SRC_BKGD_CLR           0x15dc
#define R_SCRATCH_REG0              0x15e0
#define R_SCRATCH_REG5              0x15f4
#define R_SC_LEFT                   0x1640
#define R_SC_RIGHT                  0x1644
#define R_SC_TOP                    0x1648
#define R_SC_BOTTOM                 0x164c
#define R_DP_CNTL                   0x16c0
#define   DST_X_LEFT_TO_RIGHT       (1u << 0)
#define   DST_Y_TOP_TO_BOTTOM       (1u << 1)
#define R_DP_DATATYPE               0x16c4
#define   DP_BYTE_LSB_TO_MSB        (1u << 30)
#define   DP_HOST_BIG_ENDIAN_EN     (1u << 29)
#define R_DP_MIX                    0x16c8
#define R_DP_WRITE_MASK             0x16cc
#define R_DP_CNTL_XDIR_YDIR_YMAJOR  0x16d0
#define R_DEFAULT_PITCH_OFFSET      0x16e0
#define R_DEFAULT_SC_BOTTOM_RIGHT   0x16e8
#define R_SC_TOP_LEFT               0x16ec
#define R_SC_BOTTOM_RIGHT           0x16f0
#define R_DST_PIPE_CONFIG           0x170c
#define R_DSTCACHE_CTLSTAT          0x1714
#define R_WAIT_UNTIL                0x1720
#define R_RBBM_GUICNTL              0x172c
#define R_GUI_STAT                  0x1740
#define R_HOST_DATA0                0x17c0
#define R_HOST_DATA7                0x17dc
#define R_HOST_DATA_LAST            0x17e0
#define R_DST_PITCH_OFFSET_C        0x1c80
#define R_DP_GUI_MASTER_CNTL_C      0x1c84
#define R_SC_TOP_LEFT_C             0x1c88
#define R_SC_BOTTOM_RIGHT_C         0x1c8c
#define R_RB2D_DSTCACHE_CTLSTAT     0x342c

/* ---- vertex assembly and processing ---- */
#define R_SE_VPORT_XSCALE           0x1d98  /* XOFFSET, YSCALE, ... ZOFFSET */
#define R_VAP_VF_CNTL               0x2084
#define   VF_PRIM(x)                ((x) & 0xf)
#define   VF_WALK(x)                (((x) >> 4) & 3)
#define     VF_WALK_INDICES         1
#define     VF_WALK_VERTEX_LIST     2
#define     VF_WALK_VERTEX_EMBEDDED 3
#define   VF_INDEX_32               (1u << 11)
#define   VF_NUM_VERTICES(x)        ((x) >> 16)
#define R_VAP_OUTPUT_VTX_FMT_0      0x2090
#define   VTX_FMT_PT_SIZE           (1u << 16)
#define R_VAP_OUTPUT_VTX_FMT_1      0x2094
#define R_VAP_VTE_CNTL              0x20b0
#define   VTX_XY_FMT                (1u << 8)   /* x, y already divided by w */
#define   VTX_Z_FMT                 (1u << 9)
#define   VTX_W0_FMT                (1u << 10)  /* w is w, not 1/w */
#define R_VAP_VTX_SIZE              0x20b4
#define R_VAP_VTX_NUM_ARRAYS        0x20c0  /* then the 3D_LOAD_VBPNTR body */
#define R_VAP_CNTL_STATUS           0x2140
#define   VAP_PVS_BYPASS            (1u << 8)
#define R_VAP_PROG_STREAM_CNTL_0    0x2150
#define R_VAP_PROG_STREAM_CNTL_EXT_0 0x21e0
#define R_VAP_PVS_UPLOAD_ADDRESS    0x2200
#define R_VAP_PVS_UPLOAD_DATA       0x2204
#define R_VAP_PVS_UPLOAD_DATA_2     0x2208
#define R_VAP_CLIP_CNTL             0x221c
#define   VAP_CLIP_DISABLE          (1u << 16)
#define R_VAP_GB_VERT_CLIP_ADJ      0x2220
#define R_VAP_GB_HORZ_CLIP_ADJ      0x2228
#define R_VAP_PVS_FLOW_CNTL_ADDRS_0 0x2230
#define R_VAP_PVS_FLOW_CNTL_LOOP_INDEX_0 0x2290
#define R_VAP_PVS_CODE_CNTL_0       0x22d0
#define R_VAP_PVS_CONST_CNTL        0x22d4
#define R_VAP_PVS_FLOW_CNTL_OPC     0x22dc

/* ---- setup and rasterizer ---- */
#define R_GB_SELECT                 0x401c
#define R_GB_AA_CONFIG              0x4020
#define R_TX_INVALTAGS              0x4100
#define R_TX_ENABLE                 0x4104
#define R_GA_POINT_S0               0x4200  /* then T0, S1, T1 */
#define R_GA_POINT_SIZE             0x421c
#define R_GA_POINT_MINMAX           0x4230
#define R_GA_LINE_CNTL              0x4234
#define R_GA_LINE_STIPPLE_CONFIG    0x4238
#define R_GA_LINE_STIPPLE_VALUE     0x4260
#define R_GA_LINE_S0                0x4264
#define R_GA_LINE_S1                0x4268
#define R_GA_COLOR_CONTROL          0x4278
#define R_GA_SOLID_RG               0x427c
#define R_GA_SOLID_BA               0x4280
#define R_GA_POLY_MODE              0x4288
#define R_GA_FOG_SCALE              0x4294
#define R_GA_FOG_OFFSET             0x4298
#define R_SU_POLY_OFFSET_FRONT_SCALE 0x42a4 /* FRONT_OFFSET, BACK_SCALE, ... */
#define R_SU_POLY_OFFSET_ENABLE     0x42b4
#define R_SU_CULL_MODE              0x42b8
#define R_SU_REG_DEST               0x42c8
#define R_RS_INST_COUNT             0x4304
#define R_RS_IP_0                   0x4310
#define R_RS_INST_0                 0x4330
#define R_SC_CLIPRECT_TL_0          0x43b0  /* BR_0, TL_1, BR_1, ... */
#define R_SC_CLIP_RULE              0x43d0
#define R_SC_SCISSORS_TL            0x43e0
#define R_SC_SCISSORS_BR            0x43e4
#define   SC_COORD_OFFSET           1440

/* ---- textures, one register per unit ---- */
#define R_TX_FILTER0_0              0x4400
#define R_TX_FILTER1_0              0x4440
#define R_TX_FORMAT0_0              0x4480
#define   TX_PITCH_EN               (1u << 31)
#define R_TX_FORMAT1_0              0x44c0
#define   TXF1_FORMAT(x)            ((x) & 0x1f)
#define   TXF1_SIGNED(x)            (((x) >> 5) & 0xf)  /* W, Z, Y, X */
#define   TXF1_GAMMA                (1u << 21)
#define   TXF1_YUV_TO_RGB           (1u << 22)
#define   TXF1_COORD_TYPE(x)        (((x) >> 25) & 3)
#define R_TX_FORMAT2_0              0x4500
#define R_TX_OFFSET_0               0x4540
#define R_TX_BORDER_COLOR_0         0x45c0

enum {
    TXF_X8 = 0x00, TXF_X16, TXF_Y4X4, TXF_Y8X8, TXF_Y16X16, TXF_Z3Y3X2,
    TXF_Z5Y6X5, TXF_Z6Y5X5, TXF_Z11Y11X10, TXF_Z10Y11X11, TXF_W4Z4Y4X4,
    TXF_W1Z5Y5X5, TXF_W8Z8Y8X8, TXF_W2Z10Y10X10, TXF_W16Z16Y16X16, TXF_DXT1,
    TXF_DXT3, TXF_DXT5, TXF_CXV8U8, TXF_AVYU444, TXF_VYUY422, TXF_YVYU422,
    TXF_16_MPEG, TXF_16_16_MPEG, TXF_16F, TXF_16F_16F, TXF_16F_16F_16F_16F,
    TXF_32F, TXF_32F_32F, TXF_32F_32F_32F_32F, TXF_W24_FP,
};

/* ---- fragment shader ---- */
#define R_US_CONFIG                 0x4600
#define R_US_CODE_OFFSET            0x4608
#define R_US_CODE_ADDR_0            0x4610
#define R_US_TEX_INST_0             0x4620
#define R_US_OUT_FMT_0              0x46a4
#define R_US_ALU_RGB_ADDR_0         0x46c0
#define R_US_ALU_ALPHA_ADDR_0       0x47c0
#define R_US_ALU_RGB_INST_0         0x48c0
#define R_US_ALU_ALPHA_INST_0       0x49c0
#define R_FG_FOG_BLEND              0x4bc0
#define R_FG_FOG_FACTOR             0x4bc4
#define R_FG_FOG_COLOR_R            0x4bc8  /* then G, B */
#define R_FG_ALPHA_FUNC             0x4bd4
#define R_FG_DEPTH_SRC              0x4bd8
#define R_PFS_PARAM_0_X             0x4c00

/* ---- render backend ---- */
#define R_RB3D_CCTL                 0x4e00
#define R_RB3D_CBLEND               0x4e04
#define R_RB3D_ABLEND               0x4e08
#define R_RB3D_COLOR_CHANNEL_MASK   0x4e0c
#define R_RB3D_BLEND_COLOR          0x4e10
#define R_RB3D_COLOR_CLEAR_VALUE    0x4e14
#define R_RB3D_ROPCNTL              0x4e18
#define R_RB3D_COLOROFFSET0         0x4e28
#define R_RB3D_COLORPITCH0          0x4e38
#define   COLORPITCH_ENDIAN(x)      (((x) >> 19) & 3)
#define   COLORPITCH_FORMAT(x)      (((x) >> 21) & 0xf)
#define R_RB3D_DSTCACHE_CTLSTAT     0x4e4c
#define R_RB3D_AARESOLVE_OFFSET     0x4e80
#define R_RB3D_AARESOLVE_PITCH      0x4e84
#define R_RB3D_AARESOLVE_CTL        0x4e88

enum {
    CF_ARGB1555 = 3, CF_RGB565 = 4, CF_ARGB8888 = 6, CF_ARGB32323232 = 7,
    CF_I8 = 9, CF_ARGB16161616 = 10, CF_UV88 = 13, CF_ARGB4444 = 15,
};

/* US_OUT_FMT_n */
enum {
    OF_C4_8 = 0, OF_C4_10, OF_C4_10_GAMMA, OF_C_16, OF_C2_16, OF_C4_16,
    OF_UNUSED = 15, OF_C_16_FP, OF_C2_16_FP, OF_C4_16_FP, OF_C_32_FP,
    OF_C2_32_FP, OF_C4_32_FP,
};

#define R_ZB_CNTL                   0x4f00
#define   ZB_STENCIL_ENABLE         (1u << 0)
#define   ZB_Z_ENABLE               (1u << 1)
#define   ZB_Z_WRITE_ENABLE         (1u << 2)
#define   ZB_STENCIL_FRONT_BACK     (1u << 4)
#define R_ZB_ZSTENCILCNTL           0x4f04
#define R_ZB_STENCILREFMASK         0x4f08
#define R_ZB_FORMAT                 0x4f10
#define R_ZB_ZCACHE_CTLSTAT         0x4f18
#define R_ZB_BW_CNTL                0x4f1c
#define   ZB_CB_CLEAR               (1u << 5)
#define R_ZB_DEPTHOFFSET            0x4f20
#define R_ZB_DEPTHPITCH             0x4f24
#define R_ZB_DEPTHCLEARVALUE        0x4f28
#define R_ZB_ZPASS_DATA             0x4f58
#define R_ZB_ZPASS_ADDR             0x4f5c

/* ---- type 3 packets ---- */
enum {
    P3_NOP              = 0x10,
    P3_BITBLT_RECT      = 0x1b,
    P3_3D_LOAD_VBPNTR   = 0x2f,
    P3_3D_CLEAR_ZMASK   = 0x32,
    P3_INDX_BUFFER      = 0x33,
    P3_3D_DRAW_VBUF_2   = 0x34,
    P3_3D_DRAW_IMMD_2   = 0x35,
    P3_3D_DRAW_INDX_2   = 0x36,
    P3_3D_CLEAR_HIZ     = 0x37,
    P3_3D_CLEAR_CMASK   = 0x38,
    P3_CNTL_PAINT       = 0x91,
    P3_CNTL_BITBLT      = 0x92,
    P3_CNTL_HOSTDATA_BLT = 0x94,
    P3_CNTL_PAINT_MULTI = 0x9a,
    P3_CNTL_BITBLT_MULTI = 0x9b,
};

#endif
