/**-----------------------------------------------------------------------------

 @file    gpu_reg.h
 @brief   Graphics device register definitions
 @details
 @verbatim

  This file contains the definitions of various registers and constants used
  for handling graphics devices within the HanOS kernel. It includes bit masks
  and shifts for manipulating register values, as well as addresses for memory
  mapped I/O registers related to graphics memory management, GTT (Graphics
  Translation Table), and display control.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#pragma once

#define MASKED_ENABLE(x)                (((x) << 16) | (x))
#define MASKED_DISABLE(x)               ((x) << 16)

/* 2.1.2.1 GTT Page Table Entries */

#define GTT_PAGE_SHIFT                  12
#define GTT_PAGE_SIZE                   (1 << GTT_PAGE_SHIFT)

#define GTT_ENTRY_VALID                 (1 << 0)
#define GTT_ENTRY_L3_CACHE_CONTROL      (1 << 1)
#define GTT_ENTRY_LLC_CACHE_CONTROL     (1 << 2)
#define GTT_ENTRY_GFX_DATA_TYPE         (1 << 3)
#define GTT_ENTRY_ADDR(x)               ((x) | ((x >> 28) & 0xff0))

/* 3. GFX MMIO - MCHBAR Aperture */
#define GFX_MCHBAR                      0x140000

/* Vol 1. Part 3. Memory Interface and Commands for the Render Engine */
/* 1.1.1.1 ARB_MODE – Arbiter Mode Control register */

#define ARB_MODE                        0x04030 /* R/W */

#define ARB_MODE_GGTAGDR                (1 << 0)        /* GTT Accesses GDR */
#define ARB_MODE_CCGDREN                (1 << 1)        /* Color Cache GDR Enable Bit */
#define ARB_MODE_DCGDREN                (1 << 2)        /* Depth Cache GDR Enable Bit */
#define ARB_MODE_TCGDREN                (1 << 3)        /* Texture Cache GDR Enable Bit */
#define ARB_MODE_VMC_GDR_EN             (1 << 4)        /* VMC GDR Enable */
#define ARB_MODE_AS4TS                  (1 << 5)        /* Address Swizzling for Tiled Surfaces */
#define ARB_MODE_CDPS                   (1 << 8)        /* Color/Depth Port Share Bit */
#define ARB_MODE_GAMPD_GDR              (1 << 9)        /* GAM PD GDR */
#define ARB_MODE_BLB_GDR                (1 << 10)       /* BLB GDR */
#define ARB_MODE_STC_GDR                (1 << 11)       /* STC GDR */
#define ARB_MODE_HIZ_GDR                (1 << 12)       /* HIZ GDR */
#define ARB_MODE_DC_GDR                 (1 << 13)       /* DC GDR */
#define ARB_MODE_GAM2BGTTT              (1 << 14)       /* GAM to Bypass GTT Translation */

/* Vol 3. Part 1. VGA and Extended VGA Registers */
/* 1.2.1 Sequencer Index */

#define SR_INDEX                        0x3c4
#define SR_DATA                         0x3c5

/* 1.2.3 Clocking Mode */

#define SEQ_CLOCKING                    0x01
#define SCREEN_OFF                      (1 << 5)

/* Vol 3. Part 2. PCI Registers */
/* 1.25 MGGC0 - Mirror of GMCH Graphics Control Register */

#define MGGC0                           0x50    /* In PCI Config Space */

#define GGC_LOCK                        (1 << 0)
#define GGC_IVD                         (1 << 1)        /* IGD VGA Disable */
#define GGC_GMS_SHIFT                   3       /* Graphics Mode Select */
#define GGC_GMS_MASK                    0x1f
#define GGC_GGMS_SHIFT                  8       /* GTT Graphics Memory Size */
#define GGC_GGMS_MASK                   0x3
#define GGC_VAMEN                       (1 << 14)       /* Versatile Acceleration Mode Enable */

/* This matches the IVB graphics documentation, not the IVB CPU documentation */
#define GMS_32MB                        0x05
#define GMS_48MB                        0x06
#define GMS_64MB                        0x07
#define GMS_128MB                       0x08
#define GMS_256MB                       0x09
#define GMS_96MB                        0x0A
#define GMS_160MB                       0x0B
#define GMS_224MB                       0x0C
#define GMS_352MB                       0x0D
#define GMS_0MB                         0x00
#define GMS_32MB_1                      0x01
#define GMS_64MB_1                      0x02
#define GMS_96MB_1                      0x03
#define GMS_128MB_1                     0x04
#define GMS_448MB                       0x0E
#define GMS_480MB                       0x0F
#define GMS_512MB                       0x10

#define GGMS_None                       0x00
#define GGMS_1MB                        0x01
#define GGMS_2MB                        0x02

/* 1.27 BDSM - Base Data of Stolen Memory */

#define BDSM                            0x5C    /* In PCI Config Space */

#define BDSM_LOCK                       (1 << 0)
#define BDSM_ADDR_MASK                  (0xfff << 20)

/* Vol 3. Part 3. North Display Engine Registers */
/* 3.1.1 VGA Control */

#define VGA_CONTROL                     0x41000 /* R/W */

#define VGA_DISABLE                     (1u << 31)

/* 3.7.1 ARB_CTL-Display Arbitration Control 1 */

#define ARB_CTL                         0x45000 /* R/W */

#define ARB_CTL_HP_DATA_REQUEST_LIMIT_MASK          0x7f
#define ARB_CTL_HP_PAGE_BREAK_LIMIT_SHIFT           8
#define ARB_CTL_HP_PAGE_BREAK_LIMIT_MASK            0x1f
#define ARB_CTL_TILED_ADDRESS_SWIZZLING             (1 << 13)
#define ARB_CTL_TLB_REQUEST_IN_FLIGHT_LIMIT_SHIFT   16
#define ARB_CTL_TLB_REQUEST_IN_FLIGHT_LIMIT_MASK    0x7
#define ARB_CTL_TLB_REQUEST_LIMIT_SHIFT             20
#define ARB_CTL_TLB_REQUEST_LIMIT_MASK              0x7
#define ARB_CTL_LP_WRITE_REQUEST_LIMIT_SHIFT        24
#define ARB_CTL_LP_WRITE_REQUEST_LIMIT_MASK         0x3
#define ARB_CTL_HP_QUEUE_WATERMARK_SHIFT            26
#define ARB_CTL_HP_QUEUE_WATERMARK_MASK             0x7

/* 2.16.2-3 Address Decode Channel Registers */

#define MAD_DIMM_CH0                    0x5004
#define MAD_DIMM_CH1                    0x5008

#define MAD_DIMM_A_SIZE_SHIFT           0
#define MAD_DIMM_A_SIZE_MASK            0xff
#define MAD_DIMM_B_SIZE_SHIFT           8
#define MAD_DIMM_B_SIZE_MASK            0xff
#define MAD_DIMM_AB_SIZE_MASK           0xffff
#define MAD_DIMM_A_SELECT               (1 << 16)
#define MAD_DIMM_A_DUAL_RANK            (1 << 17)
#define MAD_DIMM_B_DUAL_RANK            (1 << 18)
#define MAD_DIMM_A_X16                  (1 << 19)
#define MAD_DIMM_B_X16                  (1 << 20)
#define MAD_DIMM_RANK_INTERLEAVE        (1 << 21)
#define MAD_DIMM_ENH_INTERLEAVE         (1 << 22)
#define MAD_DIMM_ECC_MODE               (3 << 24)

/* Force Wake */

#define ECOBUS                          0xA180
#define FORCE_WAKE_MT                   0xA188
#define FORCE_WAKE                      0xA18C
/* GTSP1, Address: 130044h-130047h
 * 15:0 Multiple Force Wake GT programs this field with the multiple force wake
 * status. Software reads this field to find the status. Refer to MULTIFORCEWAKE
 * 0xA188 register description for the usage.
 */
#define FORCE_WAKE_MT_ACK               0x130044
/* Intel® Open Source HD Graphics, Intel Iris™ Graphics, and Intel Iris™ Pro
 * Graphics
 * Volume 2c: Command Reference: Registers
 * Part 1 – Registers A through L
 * GTFORCEAWAKE, P941, Address: 130090h-130093h
 * This field is no longer used. The multiple force wake mechanism has replaced
 * it. Refer to MULTIFORCEWAKE 0xA188 register description for the usage.
 */
#define FORCE_WAKE_ACK                  0x130090

/* Tile Ctrl - control register for cpu gtt access */

#define TILE_CTL                         0x101000       /* R/W */

#define TILE_CTL_SWIZZLE                (1 << 0)
#define TILE_CTL_TLB_PREFETCH_DISABLE   (1 << 2)
#define TILE_CTL_BACKSNOOP_DISABLE      (1 << 3)

/* Display Engine Registers */

/* DPLL (Display PLL) Control */
#define DPLL_A_CTRL                     0x06014
#define DPLL_B_CTRL                     0x06018

#define DPLL_VCO_ENABLE                 (1u << 31)
#define DPLL_SDVO_HIGH_SPEED            (1 << 30)
#define DPLL_DVO_2X_MODE                (1 << 30)
#define DPLL_EXT_BUFFER_ENABLE_VLV      (1 << 30)
#define DPLL_SYNCLOCK_ENABLE            (1 << 29)
#define DPLL_REF_CLK_ENABLE_VLV         (1 << 29)
#define DPLL_VGA_MODE_DIS               (1 << 28)
#define DPLL_SDVO_PHASE_SELECT          (1 << 20)

/* Power Management */
#define GEN6_RC_STATE                   0x0A094
#define GEN6_RC1_WAKE_RATE_LIMIT        0x0A098
#define GEN6_RC6_WAKE_RATE_LIMIT        0x0A09C
#define GEN6_RC6pp_WAKE_RATE_LIMIT      0x0A0A0
#define GEN6_RC_EVALUATION_INTERVAL     0x0A0A8
#define GEN6_RC_IDLE_HYSTERSIS          0x0A0AC

/* GPU Frequency Control */
#define GEN6_RPNSWREQ                   0x0A008
/* RPNSWREQ: bit 31 = SW freq req enable, bits 23:16 = freq in 50MHz units */
#define GEN6_TURBO_DISABLE              (1u << 31)      /* SW request enable */
#define GEN6_FREQ_SHIFT                 16              /* bits 23:16 */
#define GEN6_FREQ_MASK                  (0xFFu << 16)

#define GEN6_RC_VIDEO_FREQ              0x0A00C
#define GEN6_RP_DOWN_TIMEOUT            0x0A010
#define GEN6_RP_INTERRUPT_LIMITS        0x0A014
#define GEN6_RPSTAT1                    0x0A01C
/* RPSTAT1 on Skylake Gen9: current freq in bits 31:24, in 50MHz units */
#define GEN6_CAGF_SHIFT                 24
#define GEN6_CAGF_MASK                  (0xFFu << 24)
#define GEN6_RP_CONTROL                 0x0A024

/* RC6 Power Control */
#define GEN6_RC_CONTROL                 0x0A090
#define GEN6_RC_CTL_RC6_ENABLE          (1 << 18)
#define GEN6_RC_CTL_EI_MODE(x)          ((x) << 27)

/* Memory Bandwidth Monitoring */
#define GEN7_MCHBAR_MIRROR_BASE         0x140000
#define GEN7_MCHBAR_MIRROR_BASE_SNB     0x180000

/* GT Performance Monitoring */
#define GT_PERF_STATUS                  0x0A000
#define GT_PERF_LIMIT_REASONS           0x0A004

/* Display Port */
#define DP_A                            0x64000
#define DP_B                            0x64100
#define DP_C                            0x64200
#define DP_D                            0x64300

#define DP_PORT_EN                      (1u << 31)
#define DP_PIPEB_SELECT                 (1 << 30)
#define DP_PIPE_MASK                    (1 << 30)
#define DP_PIPE_SELECT_CHV(pipe)        ((pipe) << 16)
#define DP_PIPE_MASK_CHV                (3 << 16)

/* HDMI/DVI */
#define HDMIB                           0x61140
#define HDMIC                           0x61160
#define HDMID                           0x6116C

#define HDMI_PORT_EN                    (1u << 31)
#define HDMI_PIPEB_SELECT               (1 << 30)
#define HDMI_COLOR_RANGE_16_235         (1 << 8)
#define HDMI_AUDIO_ENABLE               (1 << 6)

/* Pipe Configuration */
#define PIPEACONF                       0x70008
#define PIPEBCONF                       0x71008
#define PIPECCONF                       0x72008

#define PIPE_ENABLE                     (1u << 31)
#define PIPE_STATE                      (1 << 30)
#define PIPE_PROGRESSIVE                (0 << 21)
#define PIPE_INTERLACED                 (1 << 21)

/* Plane Control */
#define DSPACNTR                        0x70180
#define DSPBCNTR                        0x71180
#define DSPCCNTR                        0x72180

#define DISPLAY_PLANE_ENABLE            (1u << 31)
#define DISPLAY_PLANE_DISABLE           0
#define DISPPLANE_GAMMA_ENABLE          (1 << 30)
#define DISPPLANE_PIXFORMAT_MASK        (0xf << 26)
#define DISPPLANE_8BPP                  (0x2 << 26)
#define DISPPLANE_BGRX555               (0x3 << 26)
#define DISPPLANE_BGRX565               (0x4 << 26)
#define DISPPLANE_BGRX888               (0x6 << 26)
#define DISPPLANE_RGBX888               (0xe << 26)

/* Cursor Control */
#define CURACNTR                        0x70080
#define CURBCNTR                        0x71080
#define CURCCNTR                        0x72080

#define CURSOR_MODE                     0x27
#define CURSOR_MODE_DISABLE             0x00
#define CURSOR_MODE_128_32B_AX          0x02
#define CURSOR_MODE_256_32B_AX          0x03
#define CURSOR_MODE_64_32B_AX           0x07
#define CURSOR_MODE_128_ARGB_AX         0x20
#define CURSOR_MODE_256_ARGB_AX         0x21
#define CURSOR_MODE_64_ARGB_AX          0x27
#define MCURSOR_PIPE_SELECT             (1 << 28)
#define MCURSOR_GAMMA_ENABLE            (1 << 26)

/* Interrupt Control */
#define DEISR                           0x44000
#define DEIMR                           0x44004
#define DEIIR                           0x44008
#define DEIER                           0x4400C

#define DE_MASTER_IRQ_CONTROL           (1u << 31)
#define DE_PCH_EVENT                    (1 << 21)
/* Haswell legacy DEIER pipe vblank bits. Ivy Bridge used 0/5/10. */
#define DE_PIPEC_VBLANK                 (1 << 23)
#define DE_PIPEB_VBLANK                 (1 << 15)
#define DE_PIPEA_VBLANK                 (1 << 7)

/* Gen8+ (Broadwell, Skylake) per-pipe interrupt registers. Pipe A starts at
 * 0x44400; the pipe stride is 0x10. The vblank bit inside a pipe register is
 * bit 0, unlike the legacy DEIER layout. */
#define GEN8_DE_PIPE_ISR(pipe)          (0x44400 + (pipe) * 0x10)
#define GEN8_DE_PIPE_IMR(pipe)          (0x44404 + (pipe) * 0x10)
#define GEN8_DE_PIPE_IIR(pipe)          (0x44408 + (pipe) * 0x10)
#define GEN8_DE_PIPE_IER(pipe)          (0x4440C + (pipe) * 0x10)
#define GEN8_PIPE_VBLANK                (1u << 0)

/* Gen8+ master gate: bit 31 enables the master, bit 16 the pipe A source. */
#define GEN8_MASTER_IRQ                 0x44200
#define GEN8_MASTER_IRQ_CONTROL         (1u << 31)
#define GEN8_DE_PIPE_IRQ(pipe)          (1u << (16 + (pipe)))

/* Gen8+ misc/port and GT interrupt blocks. The display vblank path masks them
 * so a shared GPU INTx is driven only by pipe A vblank. */
#define GEN8_DE_PORT_ISR                0x44440
#define GEN8_DE_PORT_IMR                0x44444
#define GEN8_DE_PORT_IIR                0x44448
#define GEN8_DE_PORT_IER                0x4444C
#define GEN8_DE_MISC_ISR                0x44460
#define GEN8_DE_MISC_IMR                0x44464
#define GEN8_DE_MISC_IIR                0x44468
#define GEN8_DE_MISC_IER                0x4446C
#define GEN8_GT_ISR(which)              (0x44300 + (which) * 0x10)
#define GEN8_GT_IMR(which)              (0x44304 + (which) * 0x10)
#define GEN8_GT_IIR(which)              (0x44308 + (which) * 0x10)
#define GEN8_GT_IER(which)              (0x4430C + (which) * 0x10)
#define GTIMR                           0x44014
#define GTIIR                           0x44018
#define GTIER                           0x4401C

/* Cursor Registers */
#define CURABASE                        0x70084
#define CURBBASE                        0x71084
#define CURCBASE                        0x72084

#define CURAPOS                         0x70088
#define CURBPOS                         0x71088
#define CURCPOS                         0x72088

#define CURSOR_POS_SIGN_X               (1 << 15)
#define CURSOR_POS_SIGN_Y               (1u << 31)
#define CURSOR_POS_X_MASK               0x7fff
#define CURSOR_POS_Y_MASK               0x7fff
#define CURSOR_POS_Y_SHIFT              16

/* Cursor A: FBC control (square cursors leave it 0), live surface, watermarks
 * and display-data-buffer allocation. Writing CURABASE arms the cursor. */
#define CUR_FBC_CTL_A                   0x700A0
#define CURASURFLIVE                    0x700AC
#define CUR_WM_0                        0x70140  /* levels 0..7 at +4 each */
#define CUR_WM_TRANS                    0x70168
#define CUR_BUF_CFG                     0x7017C

/* Skylake Gen9 Display — Power Wells */
#define PWR_WELL_CTL2                   0x45404
#define PWR_WELL_MISC_IO_REQ            (1u << 31)
#define PWR_WELL_MISC_IO_STATE          (1u << 30)
#define PWR_WELL_DDI_A_REQ              (1 << 3)
#define PWR_WELL_DDI_A_STATE            (1 << 2)

/* Haswell/Broadwell Gen7.5 Clocks and Watermarks */
#define HSW_LCPLL_CTL                   0x130040
#define HSW_LCPLL_PLL_LOCK              (1u << 30)
#define HSW_PORT_CLK_SEL_A              0x46140
#define HSW_CDCLK_FREQ                  0x46200

#define HSW_WM0_PIPE_A                  0x45100
#define HSW_WM1_PIPE_A                  0x45104
#define HSW_WM2_PIPE_A                  0x45108
#define HSW_WM3_PIPE_A                  0x4510C
#define HSW_WM0_PRIMARY_MASK            (0xffffu << 16)
#define HSW_WM0_PRIMARY(x)              (((x) & 0xffffu) << 16)
#define HSW_WM0_SPRITE_MASK             (0xffu << 8)
#define HSW_WM0_SPRITE(x)               (((x) & 0xffu) << 8)
#define HSW_WM0_CURSOR_MASK             0xffu
#define HSW_WM0_CURSOR(x)               ((x) & 0xffu)

/* Skylake Gen9 Display — CDCLK / DPLL */
#define LCPLL1_CTL                      0x46010
#define LCPLL_PLL_ENABLE                (1u << 31)
#define LCPLL_PLL_LOCK                  (1u << 30)
#define LCPLL1_PLL_ENABLE               (1u << 31)
#define LCPLL1_PLL_LOCK                 (1u << 30)

/* DPLL_CTRL1/2 replace Gen6 DPLL_A/B on Skylake */
#define DPLL_CTRL1                      0x6C058
#define DPLL_CTRL1_LINK_RATE_2700       0   /* HBR2 */
#define DPLL_CTRL1_LINK_RATE_1350       1   /* HBR  */
#define DPLL_CTRL1_LINK_RATE_810        2   /* RBR  */
#define DPLL_CTRL1_OVERRIDE(n)          (1 << ((n) * 6))

#define DPLL_CTRL2                      0x6C05C
#define DPLL_CTRL2_DDI_SEL_DPLL0        0
#define DPLL_CTRL2_DDI_SEL_DPLL1        1
#define DPLL_CTRL2_DDI_CLK_OVERRIDE(port) (1 << ((port) * 3))
#define DPLL_CTRL2_DDI_CLK_OFF(port)    (1 << ((port) + 15))
#define DPLL_CTRL2_DDI_CLK_SEL_MASK(port) (3 << ((port) * 3 + 1))
#define DPLL_CTRL2_DDI_CLK_SEL(clk, port) ((clk) << ((port) * 3 + 1))
#define DPLL_CTRL2_DDI_SEL_OVERRIDE(port) (1 << ((port) * 3))

/* Skylake Gen9 Display — DDI Buffer Control (port A = eDP) */
#define DDI_BUF_CTL_A                   0x64000
#define DDI_BUF_CTL_ENABLE              (1u << 31)
#define DDI_BUF_CTL_PORT_WIDTH_X1       (0 << 1)
#define DDI_BUF_CTL_PORT_WIDTH_X2       (1 << 1)
#define DDI_BUF_CTL_PORT_WIDTH_X4       (3 << 1)
#define DDI_BUF_CTL_PORT_WIDTH_MASK     (7 << 1)
#define DDI_BUF_CTL_IDLE                (1 << 7)

/* DDI AUX Channel (port A) */
#define DDI_AUX_CTL_A                   0x64010
#define DDI_AUX_CTL_SEND_BUSY           (1u << 31)
#define DDI_AUX_CTL_DONE                (1 << 30)
#define DDI_AUX_CTL_INTERRUPT           (1u << 29)
#define DDI_AUX_CTL_TIME_OUT_ERROR      (1u << 28)
#define DDI_AUX_CTL_TIME_OUT_MAX        (3u << 26)
#define DDI_AUX_CTL_TIME_OUT_400US      (0u << 26)
#define DDI_AUX_CTL_PRECHARGE_2US(n)    (((n) & 0xfu) << 16)
#define DDI_AUX_CTL_BIT_CLOCK_2X(n)     (((n) & 0x7ffu) << 0)
#define DDI_AUX_CTL_RECEIVE_ERROR       (1u << 25)
#define DDI_AUX_CTL_MSG_SIZE(n)         ((n) << 20)
/* Skylake wants the FW sync pulse (32) and sync pulse (32) fields set. */
#define DDI_AUX_CTL_SKL_SYNC            (((32 - 1) << 5) | (32 - 1))
#define DDI_AUX_DATA_A0                 0x64014

#define DP_AUX_I2C_WRITE                0x0
#define DP_AUX_I2C_READ                 0x1
#define DP_AUX_I2C_MOT                  0x4
#define DP_EDID_I2C_ADDR                0x50

/* Skylake Gen9 Display — Transcoder DDI Function Control */
#define TRANS_DDI_FUNC_CTL_A            0x60400
#define TRANS_DDI_FUNC_CTL_B            0x61400
#define TRANS_DDI_FUNC_CTL_C            0x62400
#define TRANS_DDI_FUNC_CTL_EDP          0x6F400
#define TRANS_DDI_FUNC_ENABLE           (1u << 31)
#define TRANS_DDI_SELECT_NONE           (0 << 28)
#define TRANS_DDI_SELECT_DDI_A          (0 << 28)
#define TRANS_DDI_SELECT_DDI_B          (1 << 28)
#define TRANS_DDI_SELECT_DDI_C          (2 << 28)
#define TRANS_DDI_SELECT_DDI_D          (3 << 28)
#define TRANS_DDI_SELECT_MASK           (7 << 28)
#define TRANS_DDI_MODE_HDMI             (0 << 24)
#define TRANS_DDI_MODE_DVI              (1 << 24)
#define TRANS_DDI_MODE_DP_SST           (2 << 24)
#define TRANS_DDI_MODE_DP_MST           (3 << 24)
#define TRANS_DDI_MODE_MASK             (7 << 24)
#define TRANS_DDI_BPC_8                 (0 << 20)
#define TRANS_DDI_BPC_10                (1 << 20)
#define TRANS_DDI_BPC_6                 (2 << 20)
#define TRANS_DDI_BPC_12                (3 << 20)
#define TRANS_DDI_PVSYNC                (1 << 17)
#define TRANS_DDI_PHSYNC                (1 << 16)
#define TRANS_DDI_PORT_WIDTH_X1         (0 << 1)
#define TRANS_DDI_PORT_WIDTH_X2         (1 << 1)
#define TRANS_DDI_PORT_WIDTH_X4         (3 << 1)
#define TRANS_DDI_PORT_WIDTH_MASK       (7 << 1)

/* Skylake Gen9 Display — eDP Panel Power Sequencing */
#define PP_STATUS                       0xC7200
#define PP_STATUS_ON                    (1u << 31)
#define PP_STATUS_SEQUENCE_MASK         (3 << 28)
#define PP_STATUS_SEQUENCE_NONE         (0 << 28)

#define PP_CONTROL                      0xC7204
#define PP_CONTROL_VDD_FORCE            (1 << 3)
#define PP_CONTROL_BACKLIGHT_ENABLE     (1 << 2)
#define PP_CONTROL_POWER_DOWN_RST       (1 << 1)
#define PP_CONTROL_POWER_STATE          (1 << 0)

#define PP_ON_DELAYS                    0xC7208
#define PP_OFF_DELAYS                   0xC720C
#define PP_DIVISOR                      0xC7210

/* eDP PSR (Panel Self Refresh) — disable for initial bringup */
#define EDP_PSR_CTL                     0x64900
#define EDP_PSR_ENABLE                  (1u << 31)

/* Backlight PWM */
#define BLC_PWM_CTL2                    0x48250
#define BLC_PWM_CTL                     0x48254
#define BLC_PWM_CTL_ENABLE              (1u << 31)

/* Haswell/Broadwell legacy planes */
/* HSW sprite A uses the same control/stride/position/size/surface offsets
 * as the Gen9 plane 2 block. Only the linear offset differs. */
#define HSW_SPR_CTL_A                   0x70280
#define HSW_SPR_STRIDE_A                0x70288
#define HSW_SPR_POS_A                   0x7028C
#define HSW_SPR_SIZE_A                  0x70290
#define HSW_SPR_SURF_A                  0x7029C
#define HSW_SPR_OFFSET_A                0x70284

/* Skylake Gen9 Universal Plane A (pipe A, plane 1) */
#define PLANE_CTL_1_A                   0x70180   /* same offset as DSPACNTR */
#define PLANE_CTL_ENABLE                (1u << 31)
#define PLANE_CTL_FORMAT_XRGB           (4u << 24) /* 32bpp XRGB/BGRX linear */
#define PLANE_CTL_ALPHA_MASK            (0x3u << 4)
#define PLANE_CTL_ALPHA_DISABLE         (0u << 4)
#define PLANE_CTL_ALPHA_SW_PREMULTIPLY  (2u << 4)
#define PLANE_CTL_ALPHA_HW_PREMULTIPLY  (3u << 4)
#define PLANE_CTL_TILED_LINEAR          (0u << 10)

/* Gen9: 64-byte units; Gen7.5: bytes (i915 DSPSTRIDE). */
#define PLANE_STRIDE_1_A                0x70188
#define PLANE_POS_1_A                   0x7018C   /* (y<<16)|x */
#define PLANE_SIZE_1_A                  0x70190   /* (h-1)<<16|(w-1) */
#define PLANE_SURF_1_A                  0x7019C   /* surface GPU addr, triggers flip */

/* Pipe A source size (active area): (width-1)<<16 | (height-1) */
#define PIPEASRC                        0x6001C
/* The pipe/transcoder source size stores width in the high half and height in
 * the low half, unlike PLANE_SIZE. The eDP transcoder keeps a copy in its own
 * timing block. */
#define TRANS_EDP_SRC                   0x6F01C
/* There is no pipe for the eDP transcoder; a few pipe registers are shifted
 * into it at PIPE_EDP_OFFSET (0x7F000), keeping their pipe-block offsets. So
 * its enable lives at 0x7F008 (i915 TRANSCONF(TRANSCODER_EDP)) and the source
 * region it scans at 0x7F01C (the shifted PIPESRC). */
#define TRANS_EDP_PIPE_CONF             0x7F008
#define TRANS_EDP_PIPE_SRC              0x7F01C
/* eDP transcoder DP M/N (the pixel clock is regenerated from the link clock). */
#define TRANS_EDP_DATA_M1               0x6F030
#define TRANS_EDP_DATA_N1               0x6F034
#define TRANS_EDP_LINK_M1               0x6F040
#define TRANS_EDP_LINK_N1               0x6F044

/* Pipe timing registers (pipe stride is 0x1000) */
#define PIPE_HTOTAL(pipe)               (0x60000 + (pipe) * 0x1000)
#define PIPE_HBLANK(pipe)               (0x60004 + (pipe) * 0x1000)
#define PIPE_HSYNC(pipe)                (0x60008 + (pipe) * 0x1000)
#define PIPE_VTOTAL(pipe)               (0x6000C + (pipe) * 0x1000)
#define PIPE_VBLANK(pipe)               (0x60010 + (pipe) * 0x1000)
#define PIPE_VSYNC(pipe)                (0x60014 + (pipe) * 0x1000)

/* Skylake Gen9 Universal Plane A (pipe A, plane 2 / sprite) */
#define PLANE_CTL_2_A                   0x70280
#define PLANE_STRIDE_2_A                0x70288
#define PLANE_POS_2_A                   0x7028C
#define PLANE_SIZE_2_A                  0x70290
#define PLANE_SURF_2_A                  0x7029C
#define PLANE_OFFSET_2_A                0x702A4
#define PLANE_WM_2A(level)              (0x70340 + (level) * 4)
#define PLANE_WM_TRANS_2A               0x70368
#define PLANE_BUF_CFG_2A                0x7037C
#define PLANE_CTL_3_A                   0x70380
#define PLANE_STRIDE_3_A                0x70388
#define PLANE_POS_3_A                   0x7038C
#define PLANE_SIZE_3_A                  0x70390
#define PLANE_SURF_3_A                  0x7039C
#define PLANE_OFFSET_3_A                0x703A4
#define PLANE_WM_3A(level)              (0x70440 + (level) * 4)
#define PLANE_WM_TRANS_3A               0x70468
#define PLANE_BUF_CFG_3A                0x7047C

/* Plane surface registers relative to DSPxCNTR (stride is 0x1000). DSPxSURF
 * is the surface address; DSPxLINOFF (0x04) is not the surface address. */
#define DSP_SURF(plane)                 (DSPACNTR + (plane) * 0x1000 + 0x1C)
#define DSP_STRIDE(plane)               (DSPACNTR + (plane) * 0x1000 + 0x08)
#define DSP_LINOFF(plane)               (DSPACNTR + (plane) * 0x1000 + 0x04)

/* Skylake Gen9 Display — display core power well */
#define PWR_WELL_CTL1                   0x45400
#define PWR_WELL_CTL1_DC_REQ            (1u << 31)
#define PWR_WELL_CTL1_DC_STATE          (1u << 30)
/* On Skylake the main display power well (PW_1) is index 14, so its request
 * and state bits are 29 and 28 (the older DC bits above are index 15/PW_2). */
#define PWR_WELL_CTL1_PW1_REQ           (1u << 29)
#define PWR_WELL_CTL1_PW1_STATE         (1u << 28)

/* Skylake Gen9 Display — CDCLK control */
#define CDCLK_CTL                       0x46000
#define DC_STATE_EN                     0x45504
#define DC_STATE_DISABLE                0
#define CDCLK_CTL_SEL_MASK              (7 << 0)
#define CDCLK_CTL_SEL_337_5             0
#define CDCLK_CTL_SEL_450               1
#define CDCLK_CTL_SEL_540               2
#define CDCLK_CTL_SEL_675               3
#define CDCLK_CTL_PLL_ENABLE            (1u << 27)

/* Skylake Gen9 Display — DPLL status */
#define DPLL_STATUS                     0x6C060
#define DPLL0_LOCK                      (1u << 0)
#define DPLL1_LOCK                      (1u << 1)

/* Skylake Gen9 Display — DDI buffer translation (port A) */
#define DDI_BUF_TRANS_A                 0x64E00
#define DDI_BUF_TRANS_SELECT(n)         ((n) << 24)

/* Skylake Gen9 Display — DDI DP transport control */
#define DP_TP_CTL_A                     0x64040
#define DP_TP_CTL_ENABLE                (1u << 31)
#define DP_TP_CTL_MODE_SST              (0 << 27)
#define DP_TP_CTL_FORCE_ACT             (1u << 25)
#define DP_TP_CTL_ENHANCED_FRAME_ENABLE (1 << 18)
#define DP_TP_CTL_LINK_TRAIN_MASK       (7 << 8)
#define DP_TP_CTL_LINK_TRAIN_PAT1       (0 << 8)
#define DP_TP_CTL_LINK_TRAIN_PAT2       (1 << 8)
#define DP_TP_CTL_LINK_TRAIN_PAT3       (4 << 8)
#define DP_TP_CTL_LINK_TRAIN_IDLE       (2 << 8)
#define DP_TP_CTL_LINK_TRAIN_NORMAL     (3 << 8)
#define DP_TP_STATUS_A                  0x64044
#define DP_TP_STATUS_IDLE_DONE          (1u << 28)

/* Skylake universal plane (pipe A, plane 1) extra fields */
#define PLANE_CTL_FORMAT_MASK           (0xfu << 24)
#define PLANE_CTL_FORMAT_XRGB8888       (4u << 24)      /* BGRX linear */
#define PLANE_CTL_PIPE_CSC_ENABLE       (1u << 17)
#define PLANE_OFFSET_1_A                0x701A4

/* Skylake Gen9 Display — PIPE_MISC (pixel format / bpc) */
#define PIPE_MISC_A                     0x70030
#define PIPE_MISC_BPC_MASK              (7 << 5)
#define PIPE_MISC_BPC_8                 (0 << 5)

/* Skylake Gen9 Display — pipe A scalers (1A and 2A). The firmware uses one to
 * scale a smaller boot mode up to the panel; the scaling ratio is held in the
 * phase registers, so a native 1:1 mode must detach both scalers rather than
 * leave the firmware's phases in place (i915 skl_scaler_disable()). */
#define PS_CTRL_1A                      0x68180
#define PS_WIN_POS_1A                   0x68170
#define PS_WIN_SZ_1A                    0x68174
#define PS_VPHASE_1A                    0x68188
#define PS_HPHASE_1A                    0x68194
#define PS_CTRL_2A                      0x68280
#define PS_CTRL_3A                      0x68380
#define PS_WIN_POS_2A                   0x68270
#define PS_WIN_SZ_2A                    0x68274
#define PS_SCALER_EN                    (1u << 31)

/* Skylake Gen9 Display — plane watermark and display data buffer (pipe A,
 * plane 1). The firmware sizes them for its small boot plane; a full-size
 * plane needs a bigger allocation or its fetch is cut short. */
#define PLANE_WM_1A(level)              (0x70240 + (level) * 4)
#define PLANE_WM_EN                     (1u << 31)
#define PLANE_WM_IGNORE_LINES           (1u << 30)
#define PLANE_WM_BLOCKS(n)              ((n) & 0xfff)
#define PLANE_WM_TRANS_1A               0x70268
#define PLANE_BUF_CFG_1A                0x7027C
#define PLANE_BUF_END(e)                (((e) & 0xfff) << 16)
#define PLANE_BUF_START(s)              ((s) & 0xfff)

/* Skylake Gen9 Display — transcoder clock select (pipe/trans A/B/C) */
#define TRANS_CLK_SEL_A                 0x46140
#define TRANS_CLK_SEL_B                 0x46144
#define TRANS_CLK_SEL_C                 0x46148
#define TRANS_CLK_SEL_MASK              (3u << 0)
#define TRANS_CLK_SEL_NONE              0
#define TRANS_CLK_SEL_DPLL0             1
#define TRANS_CLK_SEL_DPLL1             2

/* Skylake DP pipe/link M/N (transcoder A, stride 0x1000). The pipe regenerates
 * its pixel clock from the link symbol clock using these values. */
#define PIPE_DATA_M1_A                  0x60030
#define PIPE_DATA_N1_A                  0x60034
#define PIPE_LINK_M1_A                  0x60040
#define PIPE_LINK_N1_A                  0x60044
#define TU_SIZE_MASK                    (0x3fu << 25)
#define TU_SIZE(x)                      (((x) - 1) << 25)
#define DATA_LINK_M_N_MASK              0xffffffu

