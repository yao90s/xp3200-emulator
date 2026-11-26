/*
 * SII G9001 (SR-G9001) research machine - Epson S1C33E08.
 *
 * Derived from the BBK 9288S machine (hw/s1c33/bbk9288s.c) of this fork.
 * The CPU core, the QEMU machine plumbing, the LCD rendering helpers, the
 * NAND backend layout and the debug-PGM export all follow 9288S; everything
 * board specific is new because the E08 memory map and peripherals differ.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <glib/gstdio.h>
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/crc-ccitt.h"
#include "qemu/error-report.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "cpu.h"
#include "exec/cpu-common.h"
#include "exec/log.h"
#include "exec/translation-block.h"
#include "hw/core/boards.h"
#include "hw/core/cpu.h"
#include "hw/core/loader.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/sd/sd.h"
#include "hw/ssi/ssi.h"
#include "block/block.h"
#include "qobject/qdict.h"
#include "system/address-spaces.h"
#include "system/block-backend.h"
#include "system/memory.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "system/rtc.h"
#include "system/system.h"
#include "qemu/timer.h"
#include "ui/console.h"
#include "ui/input.h"
#include "ui/pixel_ops.h"

#define TYPE_G9001_MACHINE   MACHINE_TYPE_NAME("g9001")
#define TYPE_G9001_SPI_HOST  "g9001-spi-host"
OBJECT_DECLARE_SIMPLE_TYPE(G9001MachineState, G9001_MACHINE)

/*
 * ---------------------------------------------------------------------------
 * E08 memory map (Technical Manual I.6, p107)
 * ---------------------------------------------------------------------------
 *   Area 0   0x00000000-0x0001FFFF  A0RAM 8 KiB (mirrored over the 128 KiB)
 *   Area 1   0x00020000-0x0005FFFF  specific ROM area (reserved)
 *   Area 2   0x00060000-0x0007FFFF  reserved for debugging
 *   Area 3   0x00080000-0x000FFFFF  internal RAM (IVRAM 12 KiB + DST 2 KiB)
 *   Area 4   0x00100000-0x001FFFFF  external, 1 MiB   <- card #CE4 default
 *   Area 5   0x00200000-0x002FFFFF  external, 1 MiB
 *   Area 6   0x00300000-0x003FFFFF  IP and peripherals (internal I/O)
 *   Area 7   0x00400000-0x005FFFFF  external, 2 MiB   <- card #CE7 (SDRAMC)
 *   ...
 *   Area 19  0x10000000-0x1FFFFFFF  external, 256 MiB <- SDRAM 16 MiB
 *
 * The G9001 firmware uses SDRAM on area 19 (0x10000000) and the NAND on the
 * card interface, which is a *memory window*: #CE/#RE/#WE come from the bus,
 * while CLE/ALE/#WP/RY-BY are plain GPIO pins driven by software (manual
 * V.4.4.1, figure V.4.4.1.1).
 */
#define G9001_A0RAM_BASE        0x00000000u
#define G9001_A0RAM_SIZE        (8 * KiB)
#define G9001_AREA1_BASE        0x00020000u
#define G9001_AREA1_SIZE        (256 * KiB)
#define G9001_IVRAM_BASE        0x00080000u
#define G9001_IVRAM_SIZE        (16 * KiB)   /* Area 3 covers 0x80000-0x83fff */
#define G9001_DSTRAM_BASE       0x00084000u
#define G9001_DSTRAM_SIZE       (2 * KiB)
#define G9001_CARD4_BASE        0x00100000u
#define G9001_CARD4_SIZE        (1 * MiB)
#define G9001_CARD14_BASE       0x03000000u
#define G9001_CARD14_SIZE       (16 * MiB)
/* Area 11/12 are the other selectable #CE11 card windows; map Area 11 too so
 * firmware that re-points CARDSETUP still reaches the flash. */
#define G9001_CARD11_BASE       0x01000000u
#define G9001_CARD11_SIZE       (8 * MiB)
#define G9001_AREA7_BASE        0x00400000u
#define G9001_AREA7_SIZE        (2 * MiB)
/* Loader globals in the Area 7 alias: boot phase and event flag. */
#define G9001_FLAG_PHASE        0x004040f8u
#define G9001_FLAG_EVENT        0x004040fcu
#define G9001_IO_BASE           0x00300000u
#define G9001_IO_SIZE           0x00004000u
#define G9001_SDRAM_BASE        0x10000000u
#define G9001_DEFAULT_RAM       (32 * MiB)   /* the kernel size byte says 32 MB */
#define G9001_BOOT_STACK_TOP    0x00003f80u

#define G9001_MP3_VECTOR        0x00023000u
#define G9001_MP3_ROM           0x00023100u
#define G9001_MP3_IO            0x3f00
#define G9001_MP3_CLIP_LIMIT    (1 * MiB)

/* S1C33E08 internal I/O register addresses (Area 6). */
#define G9001_IO_MISC_BOOT      0x000018   /* pMISC_BOOT */
#define G9001_IO_INT_PK01L      0x000262   /* key input priority */
#define G9001_IO_INT_PLCDC      0x000269   /* LCDC priority */
#define G9001_IO_INT_PRTC       0x00026b   /* RTC priority */
#define G9001_IO_INT_EK01_EP03  0x000270
#define G9001_IO_INT_E16T01     0x000272
#define G9001_IO_INT_E16T45     0x000274
#define G9001_IO_INT_ERTC       0x000277   /* also port input 4-7 and ADC */
#define G9001_IO_INT_ELCDC      0x000278
#define G9001_IO_INT_FK01_FP03  0x000280
#define G9001_IO_INT_FDMA       0x000281
#define G9001_IO_INT_F16T01     0x000282
#define G9001_IO_INT_F16T45     0x000284
#define G9001_IO_INT_FRTC       0x000287   /* also port input 4-7 and ADC */
#define G9001_IO_INT_FLCDC      0x000288
#define G9001_IO_INT_HSD23_TRIG 0x000299
#define G9001_IO_INT_HSD_SWTRIG 0x00029a
#define G9001_IO_INT_RSTONLY    0x00029f
#define G9001_IO_INT_RTC_BIT    BIT(2)
#define G9001_IO_CARDSETUP      0x000300   /* pCARDSETUP */
#define G9001_IO_CARDFUNCSEL    0x000302   /* pCARDFUNCSEL05 */
#define G9001_IO_ECC_TRIGSEL    0x000310
#define G9001_IO_ECC_RSTRDY     0x000311
#define G9001_IO_ECC_ENA        0x000312
#define G9001_IO_ECC_MD         0x000313
#define G9001_IO_ECC0_BASE      0x000314   /* ECC0CP..ECC1LPH, 8 bytes */
#define G9001_IO_USB_CTL        0x000921   /* USB_Control */
#define G9001_IO_SDRAMC_INI     0x001600
#define G9001_SDRAMC_INI_READY  0x18       /* init done + ready */
#define G9001_IO_SDRAMC_CTL     0x001604
#define G9001_IO_SDRAMC_REF     0x001608
#define G9001_SDRAMC_REF_SELEN  0x80     /* byte at REF + 2 */
#define G9001_SDRAMC_REF_SELDO  0x02     /* byte at REF + 3 */
#define G9001_IO_SDRAMC_APP     0x001610
#define G9001_IO_SRAMC_BCLK     0x001500
#define G9001_IO_SRAMC_SWAIT    0x001504
#define G9001_IO_SRAMC_SIZE     0x001508
#define G9001_IO_SRAMC_BSL      0x00150c
#define G9001_IO_SRAMC_ALS      0x001510
#define G9001_IO_SPI_RXD        0x001700
#define G9001_IO_SPI_TXD        0x001704
#define G9001_IO_SPI_CTL1       0x001708
#define G9001_IO_SPI_CTL2       0x00170c
#define G9001_IO_SPI_WAIT       0x001710
#define G9001_IO_HS2_CNT    0x1140
#define G9001_IO_HS2_CTL    0x1142
#define G9001_IO_HS2_EN     0x114c
#define G9001_IO_HS2_TF     0x114e
#define G9001_IO_HS2_SADR   0x1184
#define G9001_IO_HS2_DADR   0x1188
#define G9001_IO_HS3_CNT     0x1150
#define G9001_IO_HS3_CTL     0x1152
#define G9001_IO_HS3_SCTL    0x1157
#define G9001_IO_HS3_DCTL    0x115b
#define G9001_IO_HS3_EN      0x115c
#define G9001_IO_HS3_TF      0x115e
#define G9001_IO_HS3_ADV     0x1192
#define G9001_IO_HS3_SADR    0x1194
#define G9001_IO_HS3_DADR    0x1198
#define G9001_IO_HS_MODE     0x119c
#define G9001_HS2_BIT        BIT(2)
#define G9001_HS3_BIT        BIT(3)

#define G9001_IO_SPI_STAT       0x001714
#define G9001_IO_SPI_INT        0x001718
#define G9001_IO_SPI_RXMK       0x00171c
#define G9001_IO_LCDC_INT       0x001a00
#define G9001_IO_LCDC_PS        0x001a04
#define G9001_IO_LCDC_HD        0x001a10
#define G9001_IO_LCDC_VD        0x001a14
#define G9001_IO_LCDC_MR        0x001a18
#define G9001_IO_LCDC_HDPS      0x001a20
#define G9001_IO_LCDC_VDPS      0x001a24
#define G9001_IO_LCDC_L         0x001a28
#define G9001_IO_LCDC_F         0x001a2c
#define G9001_IO_LCDC_FO        0x001a30
#define G9001_IO_LCDC_TSO       0x001a40
#define G9001_IO_LCDC_DMD       0x001a60
#define G9001_IO_LCDC_IRAM      0x001a64
#define G9001_IO_LCDC_MADD      0x001a70
#define G9001_IO_LCDC_MLADD     0x001a74
#define G9001_IO_CMU_GATEDCLK0  0x001b00
#define G9001_IO_CMU_GATEDCLK1  0x001b04
#define G9001_IO_CMU_CLKCNTL    0x001b08
#define G9001_IO_CMU_PLL        0x001b0c
#define G9001_IO_CMU_OPT        0x001b14
#define G9001_CMU_WAKEUPWT      BIT(0)
#define G9001_CMU_TMHSP         BIT(2)
#define G9001_CMU_SOSC1         BIT(0)
#define G9001_CMU_SOSC3         BIT(1)
#define G9001_CMU_PLLPOWR       BIT(0)
#define G9001_OSC1_HZ           32768
#define G9001_OSC3_HZ           48000000
#define G9001_CMU_SWITCH_CYCLES 32
#define G9001_IO_CMU_PROTECT    0x001b24
#define G9001_IO_T16_0CA        0x000780   /* pT16_CA0 */
#define G9001_IO_T16_0CLKCTL    0x0007e0   /* pT16_CLKCTL_0 */
#define G9001_T16_0_INDEX       0
#define G9001_IO_T16_4CA        0x0007a0   /* pT16_CA4 */
#define G9001_IO_T16_5CA        0x0007a8   /* pT16_CA5 */
#define G9001_IO_T16_5CLKCTL    0x0007ea   /* pT16_CLKCTL_5 */
#define G9001_T16_5_INDEX       2
#define G9001_T16_CB            2
#define G9001_T16_TC            4
#define G9001_T16_CTL           6
#define G9001_T16_REGS          8
#define G9001_IO_WDT            0x001830

/* GPIO: PnD = 0x300380 + 2n, PnDIR = PnD + 1, Pxy function = 0x3003A0 + ... */
#define G9001_IO_PORT_BASE      0x000380
#define G9001_IO_PORT_FUNC_BASE 0x0003a0
#define G9001_IO_P1_03_CFP     (G9001_IO_PORT_FUNC_BASE + 2)

#define G9001_BEEP_RATE        48000
#define G9001_BEEP_MAX_SECONDS 5
#define G9001_IO_KEYINTSEL      0x0003d0
#define G9001_IO_KEYCMP0        0x0003d2
#define G9001_IO_KEYCMP1        0x0003d3
#define G9001_IO_KEYMASK0       0x0003d4
#define G9001_IO_KEYMASK1       0x0003d5
#define G9001_KEY_PORTS         10
#define G9001_KEY_ROWS          8
#define G9001_KEY_COLS          8

/* LCDC: 640x480 4bpp mono TFT, 324 B/line, VRAM in SDRAM (see G9001 LCD doc). */
#define G9001_LCD_WIDTH         640
#define G9001_LCD_HEIGHT        480
#define G9001_LCD_BPP           4
#define G9001_LCD_STRIDE        324
#define G9001_LCD_MAX_BPP       8
#define G9001_LCDC_PSAVE_MASK   0x03
#define G9001_LCDC_DMD_TFTSEL   0x80000000u
#define G9001_LCDC_DMD_LUTPASS  0x00000010u
#define G9001_LCDC_DMD_BPP_MASK 0x00000007u

/*
 * NAND: 1 GiB, 2048+64 byte pages, 64 pages/block.
 *
 * The geometry is proven by the boot loader itself: it reads records with a
 * 4-cycle address (1 column byte + 3 row bytes, r15=1/r14=3) and record m
 * lands at byte offset m * 2112.  A 4096+128 page would put it at m * 4224.
 * The dump is 8184 blocks of 135168 bytes = 8192 blocks (1 GiB) minus the
 * eight bad blocks that were skipped when it was taken.
 */
#define G9001_NAND_PAGE_DATA    2048
#define G9001_NAND_PAGE_OOB     64
#define G9001_NAND_RAW_PAGE     (G9001_NAND_PAGE_DATA + G9001_NAND_PAGE_OOB)
#define G9001_NAND_PAGES_BLOCK  64
#define G9001_NAND_BLOCK_SIZE   (G9001_NAND_RAW_PAGE * G9001_NAND_PAGES_BLOCK)
#define G9001_NAND_BLOCKS       8184
#define G9001_NAND_TOTAL        ((uint64_t)G9001_NAND_BLOCK_SIZE * \
                                 G9001_NAND_BLOCKS)
#define G9001_NAND_MAX_PAGE     4224
#define G9001_NAND_SMALL_PAGE   512
#define G9001_NAND_SMALL_OOB    16
#define G9001_NAND_DEFAULT_ID   0x20d35195u  /* NAND08GW3B2C */
#define G9001_NAND_ID_BYTE5    0x58
#define G9001_NAND_CE_PIN      (5 * 8 + 6)  /* P5.6 / #CE11, active low */

#define G9001_TRACE_RING        64
#define G9001_MMIO_TRACE_LEN    32

typedef struct G9001TraceEntry {
    uint16_t offset;
    uint8_t size;
    bool write;
    uint32_t pc;
    uint32_t value;
} G9001TraceEntry;

typedef enum G9001NandPhase {
    G9001_NAND_IDLE,
    G9001_NAND_READ,
    G9001_NAND_PROGRAM,
    G9001_NAND_ERASE,
    G9001_NAND_STATUS,
    G9001_NAND_ID,
    G9001_NAND_RANDOM_COL,          /* 0x05: two column bytes, then 0xE0 */
} G9001NandPhase;

typedef struct G9001Nand {
    int fd;
    uint64_t size;
    uint32_t blocks;
    bool small_page;
    bool ready_low;
    bool write_protected;

    uint8_t page[G9001_NAND_MAX_PAGE];
    uint8_t program_page[G9001_NAND_MAX_PAGE];
    uint32_t page_size;             /* 2112 (boot) or 4224 (large page) */
    uint32_t data_size;             /* page_size - 64 */
    int64_t cached_page;            /* -1 when invalid */
    bool page_dirty;

    uint8_t id[5];
    unsigned id_len;
    unsigned id_ptr;

    uint8_t cmd;
    G9001NandPhase phase;
    uint8_t addr[5];
    unsigned addr_count;
    uint32_t col;
    uint32_t row;                   /* page number inside the chip */
    uint32_t data_ptr;
    uint32_t data_end;
    unsigned ecc_sector;
    bool raw_stream;                /* reading the spare area directly */
    bool large_page;                /* 5-cycle address: linear 2048+64 */
    bool ignore_ecc;                /* report a blank (all-FF) spare */
    bool spare_real;                /* direct spare reads bypass ignore_ecc */
    bool program_loaded;
    bool spare_stream;              /* col >= data_size stays in the stream */
    bool spare_per_sector;          /* spare holds 16 bytes per 512B sector */
    bool spare_lba;                 /* keep the block bookkeeping bytes */
    GHashTable *written;            /* page -> programmed bytes (RAM overlay) */

    /*
     * The dump skipped the chip's bad blocks, so the firmware's physical block
     * numbers are ahead of the dump indices by the number of skipped blocks.
     * These are the *device* block numbers that are absent from the dump.
     */
    uint32_t bad_blocks[16];
    unsigned bad_count;
} G9001Nand;

typedef struct G9001MachineState {
    MachineState parent;

    char *nand_image_path;
    char *audio_player;
    char *audio_output;
    char *beep_output;
    char *pcm_output;
    uint32_t nand_id;
    char *nand_bad_blocks;
    bool nand_save;
    bool nand_small_page;
    char *debug_lcd_dump_path;
    uint32_t debug_lcd_dump_ms;
    uint32_t debug_pc_sample_ms;
    bool trace_io;
    bool poke_fast;
    bool trace_nand;
    bool trace_nand_latch;
    bool trace_nand_latch_log;
    bool trace_nand_kernel;
    uint32_t trace_nand_kernel_pc_min;
    bool trace_irq;
    uint32_t t16_hz;
    uint32_t debug_p1_low_mask;     /* force P1 input bits low */
    uint32_t debug_usbctl;          /* 0=as written, 1=bit7 set, 2=bit7 clear */
    uint32_t debug_boot_mode;       /* value left at A0RAM 0x221 */
    uint32_t debug_key_col;         /* held key column, 0xffffffff = none */
    uint32_t debug_key_row;         /* held key row */
    uint32_t debug_gpio_low_port;   /* port whose inputs are forced */
    uint32_t debug_gpio_low_mask;
    uint32_t debug_dump_addr;
    uint32_t debug_dump_size;
    uint32_t debug_dump_ms;
    uint32_t debug_poke_addr;       /* guest byte address to poke, 0 = off */
    uint32_t debug_poke_value;
    uint32_t debug_poke_ms;
    char *debug_poke_hex;           /* optional multi-byte patch, e.g. "6c0a0640" */
    char *debug_patches;            /* "addr:hex;addr:hex" list of patches */
    char *debug_copy_spec;          /* "dst:src:len", applied once */
    uint32_t debug_copy_ms;
    bool debug_copy_once;           /* do not re-arm the copy timer */
    uint32_t debug_copy_gate;       /* copy once this guest word becomes nonzero */
    uint32_t debug_copy_until_addr; /* keep copying while this word == value ... */
    uint32_t debug_copy_until_val;  /* ... and stop as soon as it changes */
    bool debug_copy_until_set;
    char *debug_load_spec;          /* "dst:path": load a host file into guest RAM */
    bool debug_poke_fast;           /* re-arm the poke timer every 0.2 ms */
    uint32_t debug_exit_on_stall_ms;
    char *debug_dump_path;
    char *debug_io_dump_path;       /* dump the internal IO image here */
    uint32_t debug_io_dump_ms;
    char *spi_image_path;
    char *spi_card_type;
    char *mmc_cid_hex;
    char *mmc_csd_hex;
    uint32_t mmc_capacity_mb;
    bool debug_spi_test;
    bool trace_spi;
    bool debug_force_event;
    bool debug_lcd_test;
    uint32_t nand_cle_pin;          /* port * 8 + bit, 0xffffffff = not wired */
    uint32_t nand_ale_pin;
    uint32_t nand_ryby_pin;
    uint32_t nand_ecc_offset;
    bool nand_kernel_4k;
    bool nand_ignore_ecc;
    bool nand_ecc_gen;
    bool nand_spare_lba;
    bool nand_spare_real;
    bool nand_spare_stream;
    bool nand_spare_per_sector;
    bool slp_as_nop;                /* treat SLP as NOP (default on) */
} G9001MachineState;

typedef struct G9001T16 {
    bool running;
    uint16_t counter;
    uint16_t ca;
    uint16_t cb;
    uint8_t ctl;
    uint64_t frac;                  /* fractional count accumulator */
    uint64_t last_ns;
} G9001T16;

typedef struct G9001Beep {
    int64_t start_ns;
    uint32_t clock_hz;
    unsigned period_half_ticks;
    unsigned low_half_ticks;
    bool inverted;
} G9001Beep;

typedef struct G9001Mmc {
    int fd;
    uint32_t sectors;
    bool idle;
    bool multi_read;
    uint32_t next_lba;
    uint32_t block_count;
    uint32_t blocks_left;

    uint8_t cid[16];
    uint8_t csd[16];

    /* command collection */
    uint8_t cmd[6];
    unsigned cmd_len;
    /* Response delay, R1, data token, data block and CRC16. */
    uint8_t resp[1 + 1 + 1 + 1 + 512 + 2];
    unsigned resp_len;
    unsigned resp_pos;
} G9001Mmc;

typedef struct G9001Spi {
    uint32_t rxd;
    uint32_t ctl1;
    bool rxd_valid;
    bool selected;
    SSIBus *sd_bus;
    qemu_irq sd_cs;
} G9001Spi;

#define G9001_SPI_CTL1_BPT_SHIFT 10
#define G9001_SPI_CTL1_ENA       BIT(0)
#define G9001_SPI_STAT_TDEF      (1u << 4)
#define G9001_SPI_STAT_RDFF      (1u << 2)

#define G9001_SPI_SECTOR_SIZE    512
#define G9001_SPI_CS_PORT        5
#define G9001_SPI_CS            BIT(4)
#define G9001_SPI_CD            BIT(1)


typedef struct G9001Mp3 {
    GByteArray *clip;
    uint32_t buffer;
    uint32_t size;
    uint32_t transfer;
    uint32_t event;
    int32_t status;
    bool collecting;
} G9001Mp3;

typedef struct G9001State {
    QEMUTimer *pcm_timer;
    GByteArray *pcm_clip;
    unsigned pcm_rate;
    uint8_t io[G9001_IO_SIZE];
    uint8_t lcdc_seen[G9001_IO_SIZE];
    bool lcd_dirty;
    bool trace_io;
    bool poke_fast;
    bool copy_done;
    bool copy_did_run;
    QEMUTimer *copy_timer;
    uint32_t loadfile_addr;
    char *loadfile_path;
    QEMUTimer *loadfile_timer;
    uint32_t copy_period_ms;
    bool trace_nand;
    bool trace_nand_latch;
    bool trace_nand_latch_log;
    bool trace_nand_kernel;
    uint32_t trace_nand_kernel_pc_min;
    bool trace_irq;
    uint32_t debug_p1_low_mask;
    uint32_t debug_usbctl;
    uint32_t debug_boot_mode;
    uint32_t debug_key_col;
    uint32_t debug_key_row;
    uint32_t debug_gpio_low_port;
    uint32_t debug_gpio_low_mask;

    /* LCD */
    QemuConsole *con;
    uint32_t lcd_present_seq;
    int64_t lcd_last_dump;
    uint32_t nand_max_row;          /* highest page row the firmware read */
    uint64_t nand_programs;         /* pages the firmware programmed */

    /* NAND */
    G9001Nand nand;
    uint8_t nand_ecc[8];            /* last ECC bytes of the current page */
    uint32_t nand_ecc_offset;
    /* E08 ECC generator (manual V.4.6): two 256-byte areas per 512B transfer */
    struct {
        bool enabled;
        bool gen;                   /* expose the computed ECC in the registers */
        uint8_t cp[2];
        uint16_t lp[2];
        unsigned count[2];
        unsigned pos;
    } ecc;

    /* interrupt controller */
    uint8_t irq_pending_mask[16];
    uint8_t irq_level[16];
    uint8_t irq_source[16];
    bool irq_active;
    uint8_t irq_vector;
    uint8_t irq_prio;

    uint64_t hsdma_copies;
    uint32_t hsdma_last_ptr;
    uint8_t hsdma_start_latch;
    bool hsdma_busy;
    QEMUTimer *dump_timer;
    QEMUTimer *poke_timer;
    bool dump_done;
    bool io_dump_done;
    QEMUTimer *stall_timer;
    uint64_t stall_last;
    unsigned stall_count;

    /* SPI + MMC card */
    G9001Spi spi;
    G9001Mmc mmc;

    /* System tick, LCD and keyboard timers. */
    G9001T16 t16[3];
    G9001Beep beep;
    int64_t rtc_tick_ns;
    int64_t rtc_edge_read_until_ns;
    QEMUTimer *rtc_timer;
    QEMUTimer *cmu_timer;
    uint32_t cmu_active_hz;
    uint32_t cmu_resume_hz;
    QEMUTimer *t16_timer;
    uint32_t t16_hz;

    G9001Mp3 mp3;

    /* keyboard */
    uint8_t key_rows_by_column[G9001_KEY_COLS];
    uint8_t key_irq_levels[2];
    bool host_key_down[Q_KEY_CODE__MAX];

    /* tracing */
    G9001TraceEntry trace[G9001_TRACE_RING];
    unsigned trace_head;
    unsigned trace_count;
    bool trace_nand_window_seen;
    uint64_t card_reads;
    uint64_t card_writes;
    uint64_t card_win_reads[3];
    uint64_t card_win_writes[3];
    bool card_win_seen[3];

    /* machine */
    MachineState *machine;
    S1C33CPU *cpu;
    MemoryRegion a0ram;
    MemoryRegion area1;
    MemoryRegion ivram;
    MemoryRegion dstram;
    MemoryRegion io_region;
    MemoryRegion card4;
    MemoryRegion card14;
    MemoryRegion card11;
    MemoryRegion area7;
    uint8_t *area7_ptr;
    uint8_t *a0ram_ptr;
    uint8_t *ivram_ptr;
    uint8_t *sdram_ptr;

    QEMUTimer *lcd_dump_timer;
    QEMUTimer *pc_sample_timer;
    QemuInputHandlerState *kbd_handler;
} G9001State;

static G9001State *g9001_active = NULL;

static uint8_t g9001_port_data(G9001State *s, unsigned port);
static uint8_t g9001_port_dir(G9001State *s, unsigned port);
static uint8_t g9001_port_pins(G9001State *s, unsigned port);
static void g9001_update_irq(G9001State *s);
static void g9001_lcd_paint_test(G9001State *s);
static bool g9001_pin_level(G9001State *s, uint32_t pin);

/* ------------------------------------------------------------------------- */
/* helpers                                                                   */
/* ------------------------------------------------------------------------- */

static uint32_t g9001_current_pc(void)
{
    if (g9001_active == NULL || g9001_active->cpu == NULL) {
        return 0;
    }
    return g9001_active->cpu->env.pc;
}

/*
 * trace-nand-kernel normally logs the first 4096 accesses of each window, which
 * is used up long before the firmware OS runs.  A pc-min filter makes the tail
 * of the boot inspectable: low-RAM helpers (A0RAM/IVRAM, pc < 0x10000) are
 * always logged because the firmware keeps its NAND byte routines there, while
 * higher pcs only count once they reach the configured minimum.
 */
static bool g9001_knand_pc_wanted(G9001State *s, uint32_t pc)
{
    if (s->trace_nand_kernel_pc_min == 0) {
        return true;
    }
    return pc < 0x10000 || pc >= s->trace_nand_kernel_pc_min;
}

static void g9001_trace_push(G9001State *s, uint16_t offset, unsigned size,
                             bool write, uint32_t value)
{
    G9001TraceEntry *e = &s->trace[s->trace_head];

    e->offset = offset;
    e->size = size;
    e->write = write;
    e->pc = g9001_current_pc();
    e->value = value;
    s->trace_head = (s->trace_head + 1) % G9001_TRACE_RING;
    if (s->trace_count < G9001_TRACE_RING) {
        s->trace_count++;
    }
}

static void g9001_trace_dump(G9001State *s, const char *reason)
{
    unsigned i;

    info_report("g9001: I/O history before %s", reason);
    for (i = 0; i < s->trace_count; i++) {
        unsigned idx = (s->trace_head + G9001_TRACE_RING - s->trace_count + i) %
                       G9001_TRACE_RING;
        G9001TraceEntry *e = &s->trace[idx];

        fprintf(stderr, "  pc=0x%08x %s off=0x%04x size=%u val=0x%08x\n",
                e->pc, e->write ? "wr" : "rd", e->offset, e->size, e->value);
    }
}

/* ------------------------------------------------------------------------- */
/* NAND backend                                                              */
/* ------------------------------------------------------------------------- */

static bool g9001_nand_open(G9001State *s, const char *path)
{
    G9001Nand *n = &s->nand;
    struct stat st;

    n->cached_page = -1;
    n->fd = -1;
    n->blocks = G9001_NAND_BLOCKS;

    if (path == NULL || path[0] == 0) {
        return false;
    }
    n->fd = open(path, O_RDONLY | O_BINARY);
    if (n->fd < 0) {
        error_report("g9001: cannot open NAND image '%s': %s", path,
                     strerror(errno));
        return false;
    }
    if (fstat(n->fd, &st) != 0 || st.st_size <= 0) {
        error_report("g9001: cannot stat NAND image '%s'", path);
        close(n->fd);
        n->fd = -1;
        return false;
    }
    n->size = st.st_size;
    n->blocks = n->size / G9001_NAND_BLOCK_SIZE;
    info_report("g9001: NAND image '%s' %" PRIu64 " bytes = %u blocks "
                "(%u x %u B pages)", path, n->size, n->blocks,
                G9001_NAND_PAGES_BLOCK, G9001_NAND_RAW_PAGE);
    return true;
}

static void g9001_nand_close(G9001State *s)
{
    if (s->nand.written != NULL) {
        g_hash_table_destroy(s->nand.written);
        s->nand.written = NULL;
    }
    if (s->nand.fd >= 0) {
        close(s->nand.fd);
        s->nand.fd = -1;
    }
}

/*
 * The dump was taken with the chip's bad blocks skipped, so the firmware's
 * physical block numbers are ahead of the dump indices by the number of bad
 * blocks below them.  Translate a *device* page number to a dump page number;
 * reads of a bad block itself come back erased (all 0xFF).
 */
static uint32_t g9001_nand_xlate(G9001State *s, uint32_t row, bool *bad)
{
    G9001Nand *n = &s->nand;
    uint32_t blk = row / G9001_NAND_PAGES_BLOCK;
    uint32_t pg = row % G9001_NAND_PAGES_BLOCK;
    uint32_t skipped = 0;
    unsigned i;

    *bad = false;
    if (n->bad_count == 0) {
        return row;
    }
    for (i = 0; i < n->bad_count; i++) {
        if (n->bad_blocks[i] == blk) {
            *bad = true;
            return 0;
        }
        if (n->bad_blocks[i] < blk) {
            skipped++;
        }
    }
    return (blk - skipped) * G9001_NAND_PAGES_BLOCK + pg;
}

static bool g9001_nand_load_page(G9001State *s, uint32_t row)
{
    G9001Nand *n = &s->nand;
    off_t off;
    ssize_t got;
    uint32_t page;
    bool bad;
    const uint8_t *ov;

    page = g9001_nand_xlate(s, row, &bad);
    if (bad) {
        memset(n->page, 0xff, n->page_size ? n->page_size : sizeof(n->page));
        n->cached_page = -1;
        return false;
    }
    if (n->cached_page == (int64_t)page) {
        return true;
    }
    /*
     * The firmware programs the block map back onto the card and then reads it
     * again.  Writes are kept in a RAM overlay so the image file stays
     * untouched unless nand-save is on.
     */
    ov = n->written != NULL ? g_hash_table_lookup(n->written,
                                                  GUINT_TO_POINTER(page + 1))
                            : NULL;
    if (ov != NULL) {
        memcpy(n->page, ov, n->page_size);
        n->cached_page = page;
        n->page_dirty = false;
        memcpy(s->nand_ecc, n->page + n->page_size - sizeof(s->nand_ecc),
               sizeof(s->nand_ecc));
        return true;
    }
    if (n->fd < 0) {
        memset(n->page, 0xff, sizeof(n->page));
        n->cached_page = page;
        return false;
    }
    off = (off_t)page * n->page_size;
    if ((uint64_t)off >= n->size) {
        memset(n->page, 0xff, n->page_size);
        n->cached_page = page;
        return false;
    }
    got = pread(n->fd, n->page, n->page_size, off);
    if (got < 0) {
        got = 0;
    }
    if ((uint32_t)got < n->page_size) {
        memset(n->page + got, 0xff, n->page_size - got);
    }
    n->cached_page = page;
    n->page_dirty = false;
    /* "ECC always correct": expose the page's stored parity bytes. */
    memcpy(s->nand_ecc, n->page + n->page_size - sizeof(s->nand_ecc),
           sizeof(s->nand_ecc));
    if (s->trace_nand) {
        uint32_t c = n->col < n->page_size ? n->col : 0;

        info_report("g9001-nand: page %u (row %u col %u) head="
                    "%02x %02x %02x %02x %02x %02x %02x %02x",
                    page, row, n->col,
                    n->page[c + 0], n->page[c + 1], n->page[c + 2],
                    n->page[c + 3], n->page[c + 4], n->page[c + 5],
                    n->page[c + 6], n->page[c + 7]);
    }
    return true;
}

static void g9001_nand_store_page(G9001State *s)
{
    G9001Nand *n = &s->nand;

    if (n->fd < 0 || n->cached_page < 0 || !n->page_dirty) {
        return;
    }
    if (s->machine != NULL &&
        G9001_MACHINE(s->machine)->nand_save) {
        ssize_t wrote = pwrite(n->fd, n->page, n->page_size,
                               (off_t)n->cached_page * n->page_size);

        (void)wrote;
    }
    if (n->written == NULL) {
        n->written = g_hash_table_new_full(g_direct_hash, g_direct_equal,
                                           NULL, g_free);
    }
    s->nand_programs++;
    g_hash_table_replace(n->written, GUINT_TO_POINTER(n->cached_page + 1),
                         g_memdup2(n->page, n->page_size));
    n->page_dirty = false;
}

static void g9001_nand_reset(G9001State *s)
{
    G9001Nand *n = &s->nand;
    uint32_t id = s->machine != NULL ? G9001_MACHINE(s->machine)->nand_id :
                  G9001_NAND_DEFAULT_ID;

    n->cmd = 0xff;
    n->phase = G9001_NAND_IDLE;
    n->addr_count = 0;
    n->col = 0;
    n->row = 0;
    n->data_ptr = 0;
    n->data_end = 0;
    n->program_loaded = false;
    n->ready_low = false;
    n->id_len = id == G9001_NAND_DEFAULT_ID ? sizeof(n->id) : 4;
    n->id[0] = id >> 24;
    n->id[1] = id >> 16;
    n->id[2] = id >> 8;
    n->id[3] = id;
    n->id[4] = G9001_NAND_ID_BYTE5;
    n->id_ptr = 0;
    if (n->page_size == 0) {
        n->page_size = G9001_NAND_RAW_PAGE;
        n->data_size = G9001_NAND_PAGE_DATA;
    }
}

/*
 * Latch the address bytes collected so far into column/row.  The E08 boot ROM
 * uses 4 address cycles for a small-page device (1 column + 3 row bytes) and 5
 * cycles for a large-page device (2 column + 3 row bytes); the MBR reuses the
 * same convention, so the cycle count alone tells us how to split them.
 */
static void g9001_nand_latch_addr(G9001State *s)
{
    G9001Nand *n = &s->nand;

    n->large_page = n->addr_count >= 5;
    switch (n->addr_count) {
    case 5:
        n->col = n->addr[0] | (n->addr[1] << 8);
        n->row = n->addr[2] | (n->addr[3] << 8) | ((n->addr[4] & 0x0f) << 16);
        break;
    case 4:
        n->col = n->addr[0];
        n->row = n->addr[1] | (n->addr[2] << 8) | (n->addr[3] << 16);
        break;
    case 3:
        n->col = n->addr[0];
        n->row = n->addr[1] | (n->addr[2] << 8);
        break;
    case 2:
        n->col = n->addr[0];
        n->row = n->addr[1];
        break;
    default:
        break;
    }
    if (n->row > s->nand_max_row) {
        s->nand_max_row = n->row;
    }
    if ((s->trace_nand || s->trace_nand_latch) && n->addr_count) {
        info_report("g9001-nand: latch %u bytes -> col=%u row=%u "
                    "pc=0x%08x (byte offset %" PRIu64 ")",
                    n->addr_count, n->col, n->row, g9001_current_pc(),
                    (uint64_t)n->row * G9001_NAND_RAW_PAGE + n->col);
    }
    if (s->trace_nand_latch_log && n->addr_count) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "g9001-latch-log: col=%u row=%u pc=0x%08x\n",
                      n->col, n->row, g9001_current_pc());
    }
    n->addr_count = 0;
}

/*
 * The E08 card interface reads a NAND page as 512-byte sectors, each followed
 * by its 8-byte ECC (the hardware ECC unit checks exactly that layout, see
 * manual V.4.6).  The ECC bytes of all sectors live at the start of the spare
 * area, so the *stream* the firmware sees is 4 x (512 data + 8 ECC) = 2080
 * bytes for a 2 KiB page.
 */
#define G9001_NAND_SECTOR_DATA  512
#define G9001_NAND_SECTOR_ECC   8
#define G9001_NAND_SECTOR_STRIDE \
    (G9001_NAND_SECTOR_DATA + G9001_NAND_SECTOR_ECC)
#define G9001_NAND_SECTORS      (G9001_NAND_PAGE_DATA / \
                                 G9001_NAND_SECTOR_DATA)
#define G9001_NAND_STREAM_SIZE \
    (G9001_NAND_SECTOR_STRIDE * G9001_NAND_SECTORS)
#define G9001_NAND_ECC_AREA     G9001_NAND_PAGE_DATA
#define G9001_NAND_SPARE_PER_SECTOR 16

static unsigned g9001_nand_sectors(const G9001Nand *n)
{
    return n->data_size / G9001_NAND_SECTOR_DATA;
}

static unsigned g9001_nand_stream_size(const G9001Nand *n)
{
    if (n->large_page) {
        /* linear: 2048 data bytes followed by the 64-byte spare */
        return n->page_size;
    }
    /*
     * 512+16 small-page mode: each 512-byte sector is followed by its 8 ECC
     * bytes, so the stream is 4 x 520 for a 2 KiB page.
     */
    return g9001_nand_sectors(n) * G9001_NAND_SECTOR_STRIDE;
}

static unsigned g9001_nand_stream_offset(const G9001Nand *n, unsigned pos)
{
    unsigned sector = pos / G9001_NAND_SECTOR_STRIDE;
    unsigned off = pos % G9001_NAND_SECTOR_STRIDE;

    if (n->large_page) {
        return pos < n->page_size ? pos : n->page_size;
    }
    if (sector >= g9001_nand_sectors(n)) {
        /* past the interleaved sectors: the raw spare area */
        return n->data_size +
               (pos - g9001_nand_sectors(n) * G9001_NAND_SECTOR_STRIDE);
    }
    if (off < G9001_NAND_SECTOR_DATA) {
        return sector * G9001_NAND_SECTOR_DATA + off;
    }
    /*
     * The dump's spare area repeats a 16-byte group per 512-byte sector:
     * eight bytes of block bookkeeping followed by eight ECC bytes.  The
     * sector-interleaved layout puts the ECC at 16*sector+8; the older planar
     * layout assumed the ECCs were packed at the start of the spare.
     */
    if (n->spare_per_sector) {
        return n->data_size + sector * G9001_NAND_SPARE_PER_SECTOR +
               G9001_NAND_SECTOR_ECC + (off - G9001_NAND_SECTOR_DATA);
    }
    return n->data_size + sector * G9001_NAND_SECTOR_ECC +
           (off - G9001_NAND_SECTOR_DATA);
}

/*
 * Whether the current column addresses the raw spare area directly (col >=
 * page data size) or stays inside the interleaved 512+8 stream.  Which of the
 * two the card really does decides what a firmware "read at column 2048" sees,
 * so it is switchable.
 */
static bool g9001_nand_raw_col(G9001State *s)
{
    return !s->nand.spare_stream && s->nand.col >= s->nand.data_size;
}

static void g9001_ecc_reset(G9001State *s)
{
    memset(s->ecc.cp, 0, sizeof(s->ecc.cp));
    memset(s->ecc.lp, 0, sizeof(s->ecc.lp));
    memset(s->ecc.count, 0, sizeof(s->ecc.count));
    s->ecc.pos = 0;
}

/* Manual V.4.6: 6-bit column parity + 16-bit line parity per 256-byte area. */
static void g9001_ecc_byte(G9001State *s, uint8_t din)
{
    unsigned area, count;
    unsigned b[8];
    unsigned k;

    if (!s->ecc.enabled || s->ecc.pos >= 512) {
        s->ecc.pos++;
        return;
    }
    area = s->ecc.pos < 256 ? 0 : 1;
    count = s->ecc.count[area];
    for (k = 0; k < 8; k++) {
        b[k] = (din >> k) & 1;
    }
    s->ecc.cp[area] ^= (b[0] ^ b[2] ^ b[4] ^ b[6]) << 0;
    s->ecc.cp[area] ^= (b[1] ^ b[3] ^ b[5] ^ b[7]) << 1;
    s->ecc.cp[area] ^= (b[0] ^ b[1] ^ b[4] ^ b[5]) << 2;
    s->ecc.cp[area] ^= (b[2] ^ b[3] ^ b[6] ^ b[7]) << 3;
    s->ecc.cp[area] ^= (b[0] ^ b[1] ^ b[2] ^ b[3]) << 4;
    s->ecc.cp[area] ^= (b[4] ^ b[5] ^ b[6] ^ b[7]) << 5;
    if ((b[0] ^ b[1] ^ b[2] ^ b[3] ^ b[4] ^ b[5] ^ b[6] ^ b[7]) & 1) {
        for (k = 0; k < 8; k++) {
            s->ecc.lp[area] ^= ((count >> k) & 1) ? (1u << (2 * k + 1))
                                                  : (1u << (2 * k));
        }
    }
    s->ecc.count[area] = (count + 1) & 0xff;
    s->ecc.pos++;
}

/*
 * Feed one byte into the NAND command/address/data state machine.
 * `command` is true when the CLE line is asserted, `address` when ALE is.
 */
static void g9001_nand_byte(G9001State *s, bool command, bool address,
                            bool write, uint8_t *value)
{
    G9001Nand *n = &s->nand;

    if (command) {
        if (*value == 0x10 && n->phase == G9001_NAND_PROGRAM &&
            n->program_loaded) {
            memcpy(n->page, n->program_page, n->page_size);
            n->page_dirty = true;
            g9001_nand_store_page(s);
        }
        n->cmd = *value;
        if (n->cmd == 0x85 && n->phase == G9001_NAND_PROGRAM) {
            /* Random data input changes the column in the current page. */
            n->addr_count = 0;
        } else {
            n->data_ptr = 0;
            n->program_loaded = false;
        }
        if (s->trace_nand) {
            info_report("g9001-nand: cmd 0x%02x pc=0x%08x", *value,
                        g9001_current_pc());
        }
        switch (n->cmd) {
        case 0x00:
            n->phase = G9001_NAND_READ;
            n->addr_count = 0;
            break;
        case 0x30:
            /* read confirm: latch address and load the page */
            g9001_nand_latch_addr(s);
            g9001_nand_load_page(s, n->row);
            n->data_ptr = n->col;
            n->raw_stream = g9001_nand_raw_col(s);
            n->data_end = g9001_nand_stream_size(n);
            n->phase = G9001_NAND_READ;
            break;
        case 0x80:
            n->phase = G9001_NAND_PROGRAM;
            n->addr_count = 0;
            break;
        case 0x10:
            n->phase = G9001_NAND_STATUS;
            break;
        case 0x60:
            n->phase = G9001_NAND_ERASE;
            n->addr_count = 0;
            break;
        case 0xd0: {
            uint32_t base;
            uint32_t i;

            if (n->phase != G9001_NAND_ERASE || n->addr_count != 3) {
                n->phase = G9001_NAND_STATUS;
                break;
            }
            /* Block erase transmits three row bytes and no column. */
            n->row = n->addr[0] | (n->addr[1] << 8) |
                     ((n->addr[2] & 0x0f) << 16);
            /*
             * Erase acts on the whole block, not just its first page: the
             * firmware's FAT layer erases a block and then reads every page
             * back expecting 0xFF, so a single-page erase makes it report
             * "FatBid erase physical N block" and abort the boot.
             */
            base = n->row & ~(G9001_NAND_PAGES_BLOCK - 1);
            for (i = 0; i < G9001_NAND_PAGES_BLOCK; i++) {
                if (!g9001_nand_load_page(s, base + i)) {
                    continue;
                }
                memset(n->page, 0xff, sizeof(n->page));
                n->page_dirty = true;
                g9001_nand_store_page(s);
            }
            n->phase = G9001_NAND_STATUS;
            break;
        }
        case 0x70:
            n->phase = G9001_NAND_STATUS;
            break;
        case 0x90:
            n->phase = G9001_NAND_ID;
            n->id_ptr = 0;
            break;
        case 0x05:
            /*
             * Random data output ("column change"): the next two address
             * cycles are a column, and 0xE0 confirms.  The page stays loaded;
             * only the read pointer moves.  The firmware OS uses this after a
             * sequential read to get back to the spare area.
             */
            n->phase = G9001_NAND_RANDOM_COL;
            n->addr_count = 0;
            break;
        case 0xe0:
            if (n->addr_count >= 2) {
                n->col = n->addr[0] | (n->addr[1] << 8);
            }
            n->addr_count = 0;
            n->data_ptr = n->col;
            n->raw_stream = g9001_nand_raw_col(s);
            n->data_end = g9001_nand_stream_size(n);
            n->phase = G9001_NAND_READ;
            break;
        case 0xff:
            g9001_nand_reset(s);
            break;
        default:
            break;
        }
        return;
    }

    if (address) {
        if (n->addr_count < ARRAY_SIZE(n->addr)) {
            n->addr[n->addr_count++] = *value;
        }
        if (s->trace_nand) {
            info_report("g9001-nand: addr[%u] = 0x%02x pc=0x%08x",
                        n->addr_count - 1, *value, g9001_current_pc());
        }
        return;
    }

    /* data port */
    if (write) {
        switch (n->phase) {
        case G9001_NAND_PROGRAM:
            if (n->cmd == 0x85 && n->addr_count == 2 && n->program_loaded) {
                n->col = n->addr[0] | (n->addr[1] << 8);
                n->addr_count = 0;
                n->data_ptr = n->col;
                n->raw_stream = g9001_nand_raw_col(s);
            } else if (n->cmd == 0x80 && n->addr_count >= 3) {
                g9001_nand_latch_addr(s);
                n->data_ptr = n->col;
                n->raw_stream = g9001_nand_raw_col(s);
                n->program_loaded = g9001_nand_load_page(s, n->row);
                if (n->program_loaded) {
                    memcpy(n->program_page, n->page, n->page_size);
                }
            }
            if (!n->program_loaded) {
                break;
            }
            if (n->raw_stream) {
                if (n->data_ptr < n->page_size) {
                    n->program_page[n->data_ptr] &= *value;
                }
                n->data_ptr++;
            } else if (n->data_ptr < g9001_nand_stream_size(n)) {
                unsigned off = g9001_nand_stream_offset(n, n->data_ptr);

                if (off < n->page_size) {
                    n->program_page[off] &= *value;
                }
                n->data_ptr++;
            }
            break;
        default:
            break;
        }
        return;
    }

    /*
     * Address bytes are followed by data even without a confirm command
     * (the small-page read sequence), so latch as soon as data starts.
     */
    if (n->addr_count != 0 && n->phase != G9001_NAND_RANDOM_COL) {
        g9001_nand_latch_addr(s);
        g9001_nand_load_page(s, n->row);
        n->data_ptr = n->col;
        n->raw_stream = g9001_nand_raw_col(s);
        n->data_end = g9001_nand_stream_size(n);
        if (n->phase == G9001_NAND_IDLE) {
            n->phase = G9001_NAND_READ;
        }
    }
    /*
     * The ECC registers always show the sector the data pointer is in, so
     * update it on every access rather than only at sector boundaries.
     */
    if (g9001_nand_sectors(n) != 0) {
        unsigned sec = n->data_ptr / G9001_NAND_SECTOR_STRIDE;

        n->ecc_sector = MIN(sec, g9001_nand_sectors(n) - 1);
    }

    switch (n->phase) {
    case G9001_NAND_READ: {
        unsigned off;

        if (n->raw_stream) {
            *value = n->data_ptr < sizeof(n->page) ? n->page[n->data_ptr] :
                     0xff;
            if (n->ignore_ecc && !n->spare_real &&
                n->data_ptr >= n->data_size) {
                unsigned rel = n->data_ptr - n->data_size;

                if (!n->spare_lba || (rel % G9001_NAND_SPARE_PER_SECTOR) >= 8) {
                    *value = 0xff;
                }
            }
            n->data_ptr++;
        } else if (n->data_ptr < g9001_nand_stream_size(n)) {
            off = g9001_nand_stream_offset(n, n->data_ptr);
            *value = off < sizeof(n->page) ? n->page[off] : 0xff;
            if (n->ignore_ecc && off >= n->data_size) {
                *value = 0xff;
            }
            n->data_ptr++;
        } else {
            *value = 0xff;
        }
        break;
    }
    case G9001_NAND_STATUS:
        *value = n->ready_low ? 0x00 : 0xc0;
        break;
    case G9001_NAND_ID:
        *value = n->id_ptr < n->id_len ? n->id[n->id_ptr++] : 0xff;
        break;
    default:
        *value = 0xff;
        break;
    }
}

/*
 * The card interface is a plain memory window; CLE/ALE and the board's NAND
 * select are GPIO pins. Three windows are mapped because the
 * firmware moves the decode with pCARDSETUP:
 *   #CE4  -> Area 4  (0x00100000, 1 MiB)     - boot ROM / MBR default
 *   #CE11 -> Area 11 (0x01000000, 8 MiB)     - what the kernel selects (0x03)
 *   #CE11 -> Area 14 (0x03000000, 16 MiB)    - alternate decode
 * Each window keeps its own access counters so we can see which one the
 * firmware really uses.
 */
typedef enum G9001CardWin {
    G9001_CARD_WIN_4 = 0,
    G9001_CARD_WIN_11,
    G9001_CARD_WIN_14,
    G9001_CARD_WINS
} G9001CardWin;

static uint64_t g9001_card_read_win(G9001State *s, G9001CardWin win,
                                    hwaddr offset, unsigned size)
{
    G9001MachineState *gms = G9001_MACHINE(s->machine);
    uint64_t ret = 0;
    bool cle = g9001_pin_level(s, gms->nand_cle_pin);
    bool ale = g9001_pin_level(s, gms->nand_ale_pin);
    unsigned i;

    /* The firmware also probes other chip selects on the same data bus. */
    if (g9001_pin_level(s, G9001_NAND_CE_PIN)) {
        return MAKE_64BIT_MASK(0, size * 8);
    }

    if (win != G9001_CARD_WIN_4 && !s->card_win_seen[win]) {
        s->card_win_seen[win] = true;
        info_report("g9001: first card read via window %s at 0x%08" HWADDR_PRIx
                    " pc=0x%08x (cle=%d ale=%d)",
                    win == G9001_CARD_WIN_11 ? "Area11" : "Area14",
                    (hwaddr)(win == G9001_CARD_WIN_11 ? G9001_CARD11_BASE :
                             G9001_CARD14_BASE) + offset,
                    g9001_current_pc(), cle, ale);
    }
    if (!s->trace_nand_window_seen) {
        s->trace_nand_window_seen = true;
        info_report("g9001: first card window read at 0x%08" HWADDR_PRIx
                    " pc=0x%08x (cle=%d ale=%d)",
                    (hwaddr)G9001_CARD4_BASE + offset,
                    g9001_current_pc(), cle, ale);
        g9001_trace_dump(s, "first card window read");
    }

    for (i = 0; i < size; i++) {
        uint8_t v = 0xff;

        g9001_nand_byte(s, cle, ale, false, &v);
        if (!cle && !ale && s->nand.phase == G9001_NAND_READ) {
            g9001_ecc_byte(s, v);
        }
        ret |= (uint64_t)v << (8 * i);
        if (win != G9001_CARD_WIN_4 && s->trace_nand_kernel &&
            g9001_knand_pc_wanted(s, g9001_current_pc()) &&
            s->card_win_reads[win] <
                (s->trace_nand_kernel_pc_min ? (1u << 20) : 4096)) {
            info_report("g9001-knand: rd win=%u cle=%d ale=%d val=0x%02x "
                        "pc=0x%08x", win, cle, ale, v, g9001_current_pc());
        }
    }
    s->card_reads++;
    s->card_win_reads[win]++;
    return ret;
}

static void g9001_card_write_win(G9001State *s, G9001CardWin win,
                                 hwaddr offset, uint64_t value, unsigned size)
{
    G9001MachineState *gms = G9001_MACHINE(s->machine);
    bool cle = g9001_pin_level(s, gms->nand_cle_pin);
    bool ale = g9001_pin_level(s, gms->nand_ale_pin);
    unsigned i;

    if (g9001_pin_level(s, G9001_NAND_CE_PIN)) {
        return;
    }

    if (win != G9001_CARD_WIN_4 && !s->card_win_seen[win]) {
        s->card_win_seen[win] = true;
        info_report("g9001: first card write via window %s at 0x%08" HWADDR_PRIx
                    " value=0x%" PRIx64 " pc=0x%08x (cle=%d ale=%d)",
                    win == G9001_CARD_WIN_11 ? "Area11" : "Area14",
                    (hwaddr)(win == G9001_CARD_WIN_11 ? G9001_CARD11_BASE :
                             G9001_CARD14_BASE) + offset, value,
                    g9001_current_pc(), cle, ale);
    }
    if (!s->trace_nand_window_seen) {
        s->trace_nand_window_seen = true;
        info_report("g9001: first card window write at 0x%08" HWADDR_PRIx
                    " value=0x%" PRIx64 " pc=0x%08x (cle=%d ale=%d)",
                    (hwaddr)G9001_CARD4_BASE + offset, value,
                    g9001_current_pc(), cle, ale);
        g9001_trace_dump(s, "first card window write");
    }

    for (i = 0; i < size; i++) {
        uint8_t v = (value >> (8 * i)) & 0xff;

        if (win != G9001_CARD_WIN_4 && s->trace_nand_kernel &&
            g9001_knand_pc_wanted(s, g9001_current_pc()) &&
            s->card_win_writes[win] <
                (s->trace_nand_kernel_pc_min ? (1u << 20) : 4096)) {
            info_report("g9001-knand: wr win=%u cle=%d ale=%d val=0x%02x "
                        "pc=0x%08x", win, cle, ale, v, g9001_current_pc());
        }
        if (!cle && !ale && s->nand.phase == G9001_NAND_PROGRAM) {
            g9001_ecc_byte(s, v);
        }
        g9001_nand_byte(s, cle, ale, true, &v);
    }
    s->card_writes++;
    s->card_win_writes[win]++;
}

#define G9001_CARD_ACCESSORS(win_enum, name)                                  \
    static uint64_t g9001_card_read_##name(void *opaque, hwaddr offset,       \
                                           unsigned size)                     \
    {                                                                         \
        return g9001_card_read_win(opaque, win_enum, offset, size);           \
    }                                                                         \
    static void g9001_card_write_##name(void *opaque, hwaddr offset,          \
                                        uint64_t value, unsigned size)        \
    {                                                                         \
        g9001_card_write_win(opaque, win_enum, offset, value, size);          \
    }                                                                         \
    static const MemoryRegionOps g9001_card_ops_##name = {                    \
        .read = g9001_card_read_##name,                                       \
        .write = g9001_card_write_##name,                                     \
        .endianness = DEVICE_LITTLE_ENDIAN,                                   \
        .valid = { .min_access_size = 1, .max_access_size = 4,                \
                   .unaligned = true },                                       \
        .impl = { .min_access_size = 1, .max_access_size = 1 },               \
    }

G9001_CARD_ACCESSORS(G9001_CARD_WIN_4, area4);
G9001_CARD_ACCESSORS(G9001_CARD_WIN_11, area11);
G9001_CARD_ACCESSORS(G9001_CARD_WIN_14, area14);
static bool g9001_pin_level(G9001State *s, uint32_t pin)
{
    unsigned port;
    unsigned bit;

    if (pin == 0xffffffff || s->machine == NULL) {
        return false;
    }
    port = pin / 8;
    bit = pin % 8;
    if (port >= G9001_KEY_PORTS) {
        return false;
    }
    return (g9001_port_data(s, port) >> bit) & 1;
}

/* ------------------------------------------------------------------------- */
/* LCD                                                                       */
/* ------------------------------------------------------------------------- */

static uint32_t g9001_lcdc32(G9001State *s, hwaddr off)
{
    return ldl_le_p(&s->io[off]);
}

static bool g9001_lcd_on(G9001State *s)
{
    return (s->io[G9001_IO_LCDC_PS] & G9001_LCDC_PSAVE_MASK) ==
           G9001_LCDC_PSAVE_MASK;
}

static unsigned g9001_lcd_bpp(G9001State *s)
{
    uint32_t dmd = g9001_lcdc32(s, G9001_IO_LCDC_DMD);

    switch (dmd & G9001_LCDC_DMD_BPP_MASK) {
    case 0:
        return 1;
    case 1:
        return 2;
    case 2:
        return 4;
    case 3:
        return 8;
    default:
        /* The firmware's 0x80000014 selects the G9001 4bpp framebuffer. */
        return G9001_LCD_BPP;
    }
}

static unsigned g9001_lcd_stride(G9001State *s)
{
    unsigned words = extract32(g9001_lcdc32(s, G9001_IO_LCDC_MLADD), 0, 10);

    return words ? words * 4 : G9001_LCD_STRIDE;
}

static uint8_t g9001_lcd_read_pixel(const uint8_t *row, unsigned x,
                                    unsigned bpp)
{
    unsigned bit = x * bpp;
    unsigned shift = 8 - bpp - (bit & 7);

    /* In G9001 4bpp VRAM, the low nibble is the left pixel. */
    if (bpp == 4) {
        shift = bit & 7;
    }
    return extract32(row[bit >> 3], shift, bpp);
}

static uint8_t g9001_lcd_gray(G9001State *s, uint8_t pixel, unsigned bpp)
{
    uint32_t dmd = g9001_lcdc32(s, G9001_IO_LCDC_DMD); 
    uint32_t lut;
    uint8_t raw;

    if (dmd & G9001_LCDC_DMD_LUTPASS) {
        /* LUT bypassed: show the raw level spread over the full range. */
        if (bpp == 0) {
            return 0;
        }
        return pixel * 255 / ((1u << bpp) - 1);
    }
    /* LUT entry: one 32-bit register per level at 0x301AA0 + 4 * level. */
    lut = g9001_lcdc32(s, 0x1aa0 + pixel * 4);
    raw = (lut >> 8) & 0x3f;
    return (raw << 2) | (raw >> 4);
}

static uint32_t g9001_lcd_pixel(DisplaySurface *surface, uint8_t level)
{
    switch (surface_bits_per_pixel(surface)) {
    case 8:
        return rgb_to_pixel8(level, level, level);
    case 15:
        return rgb_to_pixel15(level, level, level);
    case 16:
        return rgb_to_pixel16(level, level, level);
    case 24:
        return rgb_to_pixel24(level, level, level);
    case 32:
        return rgb_to_pixel32(level, level, level);
    default:
        return 0;
    }
}

static void g9001_lcd_store_pixel(DisplaySurface *surface, int x, int y,
                                  uint32_t color)
{
    int bpp = (surface_bits_per_pixel(surface) + 7) / 8;
    uint8_t *dst = surface_data(surface) + y * surface_stride(surface) +
                   x * bpp;

    switch (bpp) {
    case 1:
        dst[0] = color;
        break;
    case 2:
        *(uint16_t *)dst = color;
        break;
    case 3:
        dst[0] = color;
        dst[1] = color >> 8;
        dst[2] = color >> 16;
        break;
    case 4:
        *(uint32_t *)dst = color;
        break;
    }
}

static const uint8_t *g9001_lcd_vram(G9001State *s, unsigned stride,
                                     unsigned bpp)
{
    uint32_t madd = g9001_lcdc32(s, G9001_IO_LCDC_MADD);
    size_t row_bytes = DIV_ROUND_UP(G9001_LCD_WIDTH * bpp, 8);
    size_t size = (G9001_LCD_HEIGHT - 1) * stride + row_bytes;

    if (s->sdram_ptr == NULL || stride < row_bytes ||
        madd < G9001_SDRAM_BASE ||
        madd - G9001_SDRAM_BASE > G9001_DEFAULT_RAM - size) {
        return NULL;
    }
    return s->sdram_ptr + (madd - G9001_SDRAM_BASE);
}

static void g9001_lcd_update(void *opaque)
{
    G9001State *s = opaque;
    DisplaySurface *surface = qemu_console_surface(s->con);
    unsigned bpp = g9001_lcd_bpp(s);
    unsigned stride = g9001_lcd_stride(s);
    const uint8_t *vram = g9001_lcd_vram(s, stride, bpp);
    uint32_t colors[1 << G9001_LCD_MAX_BPP];
    unsigned x;
    unsigned y;

    if (surface == NULL || surface_bits_per_pixel(surface) == 0) {
        return;
    }
    if (!g9001_lcd_on(s)) {
        if (s->lcd_dirty) {
            pixman_color_t white = { 0xffff, 0xffff, 0xffff, 0xffff };
            pixman_rectangle16_t panel = { 0, 0, G9001_LCD_WIDTH,
                                           G9001_LCD_HEIGHT };

            pixman_image_fill_rectangles(PIXMAN_OP_SRC, surface->image,
                                         &white, 1, &panel);
            dpy_gfx_update(s->con, 0, 0, G9001_LCD_WIDTH, G9001_LCD_HEIGHT);
            s->lcd_dirty = false;
        }
        return;
    }
    if (vram == NULL) {
        return;
    }
    for (x = 0; x < (1u << bpp); x++) {
        colors[x] = g9001_lcd_pixel(surface, g9001_lcd_gray(s, x, bpp));
    }

    for (y = 0; y < G9001_LCD_HEIGHT; y++) {
        const uint8_t *row = vram + (size_t)y * stride;

        for (x = 0; x < G9001_LCD_WIDTH; x++) {
            uint8_t pixel = g9001_lcd_read_pixel(row, x, bpp);

            g9001_lcd_store_pixel(surface, x, y, colors[pixel]);
        }
    }
    dpy_gfx_update(s->con, 0, 0, G9001_LCD_WIDTH, G9001_LCD_HEIGHT);
    s->lcd_dirty = false;
}

static void g9001_lcd_invalidate(void *opaque)
{
    G9001State *s = opaque;

    dpy_gfx_update(s->con, 0, 0, G9001_LCD_WIDTH, G9001_LCD_HEIGHT);
}

static const GraphicHwOps g9001_lcd_ops = {
    .invalidate = g9001_lcd_invalidate,
    .gfx_update = g9001_lcd_update,
};

static void g9001_stall_check(void *opaque)
{
    G9001State *s = opaque;
    G9001MachineState *gms = G9001_MACHINE(s->machine);
    uint64_t progress = s->card_reads + s->card_writes + s->hsdma_copies;

    if (progress == s->stall_last) {
        s->stall_count++;
    } else {
        s->stall_count = 0;
        s->stall_last = progress;
    }
    if (s->stall_count >= 4) {
        info_report("g9001-stall: no NAND progress for %u ticks; "
                    "card=%" PRIu64 "/%" PRIu64 " hsdma=%" PRIu64
                    " pc=0x%08x", s->stall_count, s->card_reads,
                    s->card_writes, s->hsdma_copies, g9001_current_pc());
        qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
        return;
    }
    timer_mod(s->stall_timer,
              qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) +
              (gms->debug_exit_on_stall_ms ? gms->debug_exit_on_stall_ms :
               1000));
}

static void g9001_mem_dump(void *opaque)
{
    G9001State *s = opaque;
    G9001MachineState *gms = G9001_MACHINE(s->machine);
    uint8_t *buf;
    int fd;

    if (s->dump_done || gms->debug_dump_path == NULL || gms->debug_dump_size == 0) {
        return;
    }
    s->dump_done = true;
    buf = g_malloc0(gms->debug_dump_size);
    address_space_read(&address_space_memory, (hwaddr)gms->debug_dump_addr,
                       MEMTXATTRS_UNSPECIFIED, buf, gms->debug_dump_size);
    fd = open(gms->debug_dump_path, O_WRONLY | O_CREAT | O_TRUNC | O_BINARY,
              0644);
    if (fd < 0) {
        error_report("g9001: cannot write memory dump '%s': %s",
                     gms->debug_dump_path, strerror(errno));
    } else {
        ssize_t wrote = write(fd, buf, gms->debug_dump_size);

        close(fd);
        info_report("g9001: dumped %u bytes at 0x%08x to %s (%zd written)",
                    gms->debug_dump_size, gms->debug_dump_addr,
                    gms->debug_dump_path, wrote);
    }
    g_free(buf);
}

/* Dump the machine's internal IO register image (the 0x300000 window). */
static void g9001_io_dump(void *opaque)
{
    G9001State *s = opaque;
    G9001MachineState *gms = G9001_MACHINE(s->machine);
    int fd;

    if (s->io_dump_done || gms->debug_io_dump_path == NULL) {
        return;
    }
    s->io_dump_done = true;
    fd = open(gms->debug_io_dump_path, O_WRONLY | O_CREAT | O_TRUNC | O_BINARY,
              0644);
    if (fd < 0) {
        error_report("g9001: cannot write IO dump '%s': %s",
                     gms->debug_io_dump_path, strerror(errno));
    } else {
        ssize_t wrote = write(fd, s->io, G9001_IO_SIZE);

        close(fd);
        info_report("g9001: dumped IO image (%u bytes) to %s (%zd written)",
                    (unsigned)G9001_IO_SIZE, gms->debug_io_dump_path, wrote);
    }
}

/*
 * Device-side writes into guest RAM do NOT go through the CPU's store path, so the
 * TCG translation cache is not invalidated automatically.  Any injected code would
 * therefore keep running the previously translated block.  Flush the range
 * explicitly after every diagnostic write.
 */
static void g9001_flush_tb(uint32_t start, uint32_t len)
{
    CPUState *cpu = qemu_get_cpu(0);

    if (cpu == NULL || len == 0) {
        return;
    }
    tb_invalidate_phys_range(cpu, (tb_page_addr_t)start,
                             (tb_page_addr_t)(start + len - 1));
}

static void g9001_load_host_file(G9001State *s, uint32_t dst, const char *path);

/* Timed variant of debug-load-file: drop a host file in at a chosen virtual time. */
static void g9001_loadfile_cb(void *opaque)
{
    G9001State *s = opaque;

    if (s->loadfile_path == NULL) {
        return;
    }
    g9001_load_host_file(s, s->loadfile_addr, s->loadfile_path);
    g_clear_pointer(&s->loadfile_path, g_free);
}

/* Load a host file straight into guest RAM (diagnostic what-if knob). */
static void g9001_load_host_file(G9001State *s, uint32_t dst, const char *path)
{
    gchar *data = NULL;
    gsize len = 0;
    GError *err = NULL;

    if (!g_file_get_contents(path, &data, &len, &err)) {
        error_report("g9001: cannot read '%s': %s", path,
                     err ? err->message : "unknown error");
        if (err != NULL) {
            g_error_free(err);
        }
        return;
    }
    if (len == 0 || len > 16 * 1024 * 1024) {
        error_report("g9001: '%s' has unusable size %zu", path, len);
        g_free(data);
        return;
    }
    address_space_write(&address_space_memory, (hwaddr)dst,
                        MEMTXATTRS_UNSPECIFIED, (const uint8_t *)data, len);
    g9001_flush_tb(dst, (uint32_t)len);
    info_report("g9001: loaded %zu bytes from '%s' at 0x%x", len, path, dst);
    g_free(data);
}

/* One-shot block copy inside guest RAM (diagnostic what-if knob). */
static void g9001_copy_cb(void *opaque)
{
    G9001State *s = opaque;
    G9001MachineState *gms = G9001_MACHINE(s->machine);
    unsigned long dst = 0, src = 0, len = 0;
    uint8_t *buf;

    if (gms->debug_copy_spec == NULL) {
        return;
    }
    {
        const char *q = gms->debug_copy_spec;
        char *end = NULL;

        dst = strtoul(q, &end, 0);
        if (end == q || *end != ':') {
            dst = 0;
        } else {
            q = end + 1;
            src = strtoul(q, &end, 0);
            if (end == q || *end != ':') {
                dst = 0;
            } else {
                len = strtoul(end + 1, &end, 0);
            }
        }
    }
    if (dst == 0 || len == 0 || len > 4 * 1024 * 1024) {
        error_report("g9001: bad debug-copy spec '%s'", gms->debug_copy_spec);
        return;
    }
    /*
     * Optional stop condition, checked BEFORE copying so a copy never races with
     * the firmware's own relocation: keep copying while the guest word at
     * debug_copy_until_addr still equals the expected value, and stop (without
     * copying) as soon as it changes.
     */
    if (gms->debug_copy_until_set && s->copy_did_run) {
        uint32_t cur = 0;

        address_space_read(&address_space_memory,
                           (hwaddr)gms->debug_copy_until_addr,
                           MEMTXATTRS_UNSPECIFIED, &cur, 4);
        if (cur != gms->debug_copy_until_val) {
            info_report("g9001: copy stop: 0x%x is 0x%x (expected 0x%x) at %" PRId64
                        " ms", gms->debug_copy_until_addr, cur,
                        gms->debug_copy_until_val,
                        qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL));
            return;                     /* do not re-arm: stop for good */
        }
    }
    /*
     * Optional state gate: wait until the guest word at debug_copy_gate is
     * nonzero (i.e. the firmware has written its own data there) *and* the
     * source's first word is nonzero (i.e. the payload has arrived).  This
     * makes the copy independent of wall/virtual clock pacing.
     */
    if (gms->debug_copy_gate != 0) {
        uint32_t gate_v = 0, src_v = 0;

        address_space_read(&address_space_memory, (hwaddr)gms->debug_copy_gate,
                           MEMTXATTRS_UNSPECIFIED, &gate_v, 4);
        address_space_read(&address_space_memory, (hwaddr)src,
                           MEMTXATTRS_UNSPECIFIED, &src_v, 4);
        if (gate_v == 0) {
            timer_mod(s->copy_timer,
                      qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) +
                      (s->copy_period_ms ? s->copy_period_ms : 1));
            return;
        }
        if (src_v == 0) {       /* payload not in place yet: keep waiting */
            timer_mod(s->copy_timer,
                      qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) +
                      (s->copy_period_ms ? s->copy_period_ms : 1));
            return;
        }
        info_report("g9001: debug-copy gate 0x%x opened", gms->debug_copy_gate);
    }
    buf = g_malloc(len);
    address_space_read(&address_space_memory, (hwaddr)src,
                       MEMTXATTRS_UNSPECIFIED, buf, len);
    address_space_write(&address_space_memory, (hwaddr)dst,
                        MEMTXATTRS_UNSPECIFIED, buf, len);
    g9001_flush_tb((uint32_t)dst, (uint32_t)len);
    g_free(buf);
    info_report("g9001: copied %lu bytes 0x%lx -> 0x%lx (at %" PRId64 " ms)",
                len, src, dst, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL));
    s->copy_did_run = true;
    if (s->copy_timer != NULL && s->copy_period_ms != 0 &&
        !gms->debug_copy_once) {
        timer_mod(s->copy_timer,
                  qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + s->copy_period_ms);
    }
}

/* Re-apply a one-byte value to a guest address (diagnostic what-if knob).
 * It repeats because the firmware may clear the byte during init; the point is
 * to make the value visible whenever a given read happens. */
static void g9001_poke_cb(void *opaque)
{
    G9001State *s = opaque;
    G9001MachineState *gms = G9001_MACHINE(s->machine);

    if (gms->debug_patches != NULL && gms->debug_patches[0] != '\0') {
        const char *q = gms->debug_patches;

        while (*q) {
            char *end = NULL;
            unsigned long a = strtoul(q, &end, 0);
            const char *p2;
            hwaddr addr;

            if (end == q || *end != ':' || a == 0) {
                break;
            }
            addr = (hwaddr)a;
            p2 = end + 1;
            while (p2[0] && p2[1] && *p2 != ';') {
                unsigned v = 0;
                if (sscanf(p2, "%2x", &v) != 1) {
                    break;
                }
                address_space_stb(&address_space_memory, addr++, v,
                                  MEMTXATTRS_UNSPECIFIED, NULL);
                p2 += 2;
            }
            q = (*p2 == ';') ? p2 + 1 : p2;
        }
    } else if (gms->debug_poke_hex != NULL && gms->debug_poke_hex[0] != '\0') {
        const char *p = gms->debug_poke_hex;
        hwaddr a = gms->debug_poke_addr;

        while (p[0] && p[1]) {
            unsigned v = 0;
            if (sscanf(p, "%2x", &v) != 1) {
                break;
            }
            address_space_stb(&address_space_memory, a++, v,
                              MEMTXATTRS_UNSPECIFIED, NULL);
            p += 2;
        }
    } else {
        address_space_stb(&address_space_memory, (hwaddr)gms->debug_poke_addr,
                          gms->debug_poke_value & 0xff,
                          MEMTXATTRS_UNSPECIFIED, NULL);
    }
    /* Re-arm quickly: the firmware may memset a region and jump into it
     * within the same millisecond, which would otherwise eat the patch. */
    timer_mod(s->poke_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              (s->poke_fast ? 200000 : 10000000));
}

static void g9001_lcd_dump_pgm(G9001State *s, const char *path)
{
    unsigned bpp = g9001_lcd_bpp(s);
    unsigned stride = g9001_lcd_stride(s);
    const uint8_t *vram = g9001_lcd_vram(s, stride, bpp);
    g_autofree char *header = NULL;
    g_autofree uint8_t *image = NULL;
    unsigned x;
    unsigned y;
    GError *gerr = NULL;

    if (path == NULL || path[0] == 0) {
        path = "g9001-lcd.pgm";
    }
    if (vram == NULL) {
        info_report("g9001-lcd: no VRAM (MADD=0x%08x); dumping white",
                    g9001_lcdc32(s, G9001_IO_LCDC_MADD));
    }
    header = g_strdup_printf("P5\n%u %u\n255\n", G9001_LCD_WIDTH,
                             G9001_LCD_HEIGHT);
    image = g_malloc(G9001_LCD_WIDTH * G9001_LCD_HEIGHT);

    for (y = 0; y < G9001_LCD_HEIGHT; y++) {
        const uint8_t *row = vram ? vram + (size_t)y * stride : NULL;

        for (x = 0; x < G9001_LCD_WIDTH; x++) {
            uint8_t gray = 255;

            if (row) {
                gray = g9001_lcd_gray(s, g9001_lcd_read_pixel(row, x, bpp), bpp);
            }
            image[y * G9001_LCD_WIDTH + x] = gray;
        }
    }

    {
        GByteArray *out = g_byte_array_sized_new(strlen(header) +
                                                 G9001_LCD_WIDTH *
                                                 G9001_LCD_HEIGHT);
        g_byte_array_append(out, (const uint8_t *)header, strlen(header));
        g_byte_array_append(out, image, G9001_LCD_WIDTH * G9001_LCD_HEIGHT);
        if (!g_file_set_contents(path, (const char *)out->data, out->len,
                                 &gerr)) {
            info_report("g9001-lcd: dump to %s failed: %s", path,
                        gerr ? gerr->message : "unknown");
            g_clear_error(&gerr);
        } else {
            info_report("g9001-lcd: dumped %ux%u %ubpp to %s (levels 0..%u)",
                        G9001_LCD_WIDTH, G9001_LCD_HEIGHT, bpp, path,
                        (1u << bpp) - 1);
        }
        g_byte_array_unref(out);
    }
}

static void g9001_lcd_dump_cb(void *opaque)
{
    G9001State *s = opaque;
    G9001MachineState *gms = G9001_MACHINE(s->machine);

    if (gms->debug_lcd_test) {
        g9001_lcd_paint_test(s);
    }
    g9001_lcd_dump_pgm(s, gms->debug_lcd_dump_path);
}

static void g9001_pc_sample_cb(void *opaque)
{
    G9001State *s = opaque;
    G9001MachineState *gms = G9001_MACHINE(s->machine);

    /*
     * Diagnostic: the loader clears [0x4040FC] and spins on `halt` until it
     * becomes non-zero (0x400df4/0x400dfe).  Nothing in the loaded image ever
     * sets it, so optionally fake the event to see what the rest of the boot
     * would do.
     */
    if (gms->debug_force_event && s->sdram_ptr != NULL) {
        uint32_t pc = g9001_current_pc();

        if (pc >= 0x400df4 && pc <= 0x400dfe) {
            info_report("g9001-dbg: idle wait reached (event flag kept set)");
        }
    }

    info_report("g9001-pc: pc=0x%08x sp=0x%08x psr=0x%08x ttbr=0x%08x "
                "lcd_ps=0x%02x madd=0x%08x disp=0x%08x a0221=0x%02x "
                "a03f3=0x%02x card=%" PRIu64 "/%" PRIu64 " maxrow=%u prog=%" PRIu64
                " t16(ctl=0x%02x "
                "cnt=%u ca=%u cb=%u ie=0x%02x il=0x%02x fl=0x%02x)",
                g9001_current_pc(), s->cpu->env.sp, s->cpu->env.psr,
                s->cpu->env.ttbr, s->io[G9001_IO_LCDC_PS],
                g9001_lcdc32(s, G9001_IO_LCDC_MADD),
                s->a0ram_ptr != NULL ? ldl_le_p(s->a0ram_ptr + 0x678) : 0,
                s->a0ram_ptr != NULL ? s->a0ram_ptr[0x221] : 0,
                s->a0ram_ptr != NULL ? s->a0ram_ptr[0x3f3] : 0,
                s->card_reads, s->card_writes, s->nand_max_row,
                s->nand_programs,
                s->t16[0].ctl, s->t16[0].counter, s->t16[0].ca, s->t16[0].cb,
                s->io[G9001_IO_INT_E16T01], s->io[0x0266],
                s->io[0x0282]);
    timer_mod(s->pc_sample_timer,
              qemu_clock_get_ms(QEMU_CLOCK_REALTIME) +
              gms->debug_pc_sample_ms);
}

/* ------------------------------------------------------------------------- */
/* GPIO / keyboard                                                           */
/* ------------------------------------------------------------------------- */

/*
 * Key matrix from docs/G9001_显示与键盘分析.md section 2:
 *   columns (driven low one at a time): P1.3, P4.1, P4.2, P4.3,
 *                                       P3.2, P3.3, P3.4, P3.5
 *   rows    (read back, idle high)    : P6.0..P6.3, P7.0..P7.2, P6.4
 *   scan code = (column << 8) | row
 */
static const struct {
    uint8_t port;
    uint8_t bit;
} g9001_key_col_pin[G9001_KEY_COLS] = {
    { 1, 3 }, { 4, 1 }, { 4, 2 }, { 4, 3 },
    { 3, 2 }, { 3, 3 }, { 3, 4 }, { 3, 5 },
};

static const struct {
    uint8_t port;
    uint8_t bit;
} g9001_key_row_pin[G9001_KEY_ROWS] = {
    { 6, 0 }, { 6, 1 }, { 6, 2 }, { 6, 3 },
    { 7, 0 }, { 7, 1 }, { 7, 2 }, { 6, 4 },
};

static uint8_t g9001_port_data(G9001State *s, unsigned port)
{
    if (port >= G9001_KEY_PORTS) {
        return 0;
    }
    return s->io[G9001_IO_PORT_BASE + port * 2];
}

static uint8_t g9001_port_dir(G9001State *s, unsigned port)
{
    if (port >= G9001_KEY_PORTS) {
        return 0;
    }
    return s->io[G9001_IO_PORT_BASE + port * 2 + 1];
}

static uint8_t g9001_row_inputs(G9001State *s)
{
    uint8_t driven_rows = 0;

    for (unsigned col = 0; col < G9001_KEY_COLS; col++) {
        unsigned port = g9001_key_col_pin[col].port;
        unsigned bit = g9001_key_col_pin[col].bit;

        if ((g9001_port_dir(s, port) & BIT(bit)) &&
            !(g9001_port_data(s, port) & BIT(bit))) {
            driven_rows |= s->key_rows_by_column[col];
        }
    }
    return ~driven_rows;
}

/* Map the eight row lines onto P6/P7 exactly like the scan routine does. */
static uint8_t g9001_port_pins(G9001State *s, unsigned port)
{
    G9001MachineState *gms = G9001_MACHINE(s->machine);
    uint8_t dir = g9001_port_dir(s, port);
    uint8_t out = g9001_port_data(s, port) & dir;
    uint8_t in = 0xff;
    uint8_t rows = g9001_row_inputs(s);
    uint32_t byby = gms->nand_ryby_pin;
    unsigned i;

    /* The low-power hand-off waits for the active-high input at P8.0 to drop. */
    if (port == 8) {
        in &= ~BIT(0);
    }
    /* SDCardDetect samples the active-low socket switch on P0.1. */
    if (port == 0 && (s->mmc.fd >= 0 || s->spi.sd_bus)) {
        in &= ~G9001_SPI_CD;
    }
    /* P5.7 is the NAND boot page-size strap (E08 manual D.2). */
    if (port == 5 && gms->nand_small_page) {
        in &= ~BIT(7);
    }
    for (i = 0; i < G9001_KEY_ROWS; i++) {
        unsigned rport = g9001_key_row_pin[i].port;
        unsigned rbit = g9001_key_row_pin[i].bit;

        if (rport != port) {
            continue;
        }
        if (rows & (1u << i)) {
            in |= (1u << rbit);
        } else {
            in &= ~(1u << rbit);
        }
    }
    /* NAND RY/#BY: high while ready, low while the array is busy. */
    if (byby != 0xffffffff && byby / 8 == port) {
        if (s->nand.ready_low) {
            in &= ~(1u << (byby % 8));
        } else {
            in |= (1u << (byby % 8));
        }
    }
    if (port == 1 && s->debug_p1_low_mask != 0) {
        in &= ~(s->debug_p1_low_mask & 0xff);
    }
    if (port == s->debug_gpio_low_port && s->debug_gpio_low_mask != 0) {
        in &= ~(s->debug_gpio_low_mask & 0xff);
    }
    return out | (in & ~dir);
}

static void g9001_key_irq_sample(G9001State *s, bool detect_edges)
{
    /* E08 manual VI.1.6.3: the two key interrupt input multiplexers. */
    static const uint8_t ports[2][8] = {
        { 0, 1, 2, 4, 6, 5, 8, 9 },
        { 0, 1, 2, 3, 6, 7, 8, 9 },
    };
    static const uint8_t shifts[] = { 4, 4, 4, 0, 4, 0, 4, 4 };
    uint8_t flags = 0;

    for (unsigned bank = 0; bank < 2; bank++) {
        unsigned sel = extract32(s->io[G9001_IO_KEYINTSEL], 4 * bank, 3);
        unsigned shift = bank ? shifts[sel] : 0;
        uint8_t width_mask = bank ? (sel == 6 ? 0x03 : 0x0f) : 0x1f;
        uint8_t level = g9001_port_pins(s, ports[bank][sel]) >> shift;
        uint8_t old = s->key_irq_levels[bank];
        uint8_t cmp = s->io[G9001_IO_KEYCMP0 + bank];
        uint8_t mask = s->io[G9001_IO_KEYMASK0 + bank] & width_mask;

        s->key_irq_levels[bank] = level;
        if (detect_edges && ((old ^ level) & ~(old ^ cmp) & mask)) {
            flags |= BIT(4 + bank);
        }
    }
    if (flags) {
        s->io[G9001_IO_INT_FK01_FP03] |= flags;
        g9001_update_irq(s);
    }
}

/* ------------------------------------------------------------------------- */
/* SPI + MMC/SD card (E08 SPI module at 0x301700, SPI mode card)             */
/* ------------------------------------------------------------------------- */

/* SPI SD cards use QEMU's SSI SD model. The dictionary card uses legacy MMC
 * commands and a raw image whose capacity is not a power of two. */
static void g9001_sd_open(G9001State *s, const char *path)
{
    G9001Spi *spi = &s->spi;
    QDict *options = qdict_new();
    BlockBackend *blk;
    DeviceState *host = qdev_new(TYPE_G9001_SPI_HOST);
    DeviceState *adapter;
    DeviceState *card = qdev_new(TYPE_SD_CARD_SPI);

    qdict_put_str(options, "driver", "raw");
    blk = blk_new_open(path, NULL, options, BDRV_O_RDWR, &error_fatal);
    object_property_add_child(OBJECT(s->machine), "spi-host", OBJECT(host));
    spi->sd_bus = ssi_create_bus(host, "spi");
    qdev_realize_and_unref(host, NULL, &error_fatal);
    adapter = ssi_create_peripheral(spi->sd_bus, "ssi-sd");
    spi->sd_cs = qdev_get_gpio_in_named(adapter, SSI_GPIO_CS, 0);
    qemu_set_irq(spi->sd_cs, 1);
    qdev_prop_set_drive_err(card, "drive", blk, &error_fatal);
    qdev_realize_and_unref(card, qdev_get_child_bus(adapter, "sd-bus"),
                           &error_fatal);
    blk_unref(blk);
}

static uint8_t g9001_mmc_identity_crc(const uint8_t *bytes)
{
    uint8_t crc = 0;
    unsigned i, bit;

    for (i = 0; i < 15; i++) {
        uint8_t value = bytes[i];

        for (bit = 0; bit < 8; bit++) {
            crc = (crc << 1) ^ (((crc ^ value) & 0x80) ? 0x12 : 0);
            value <<= 1;
        }
    }
    return crc | 1;
}

static void g9001_mmc_set_csd(G9001Mmc *m, uint32_t sectors)
{
    uint32_t c_size;
    unsigned mult = 0;
    unsigned unit = 4;

    while (mult < 7 && (sectors % unit || sectors / unit > 4096)) {
        mult++;
        unit <<= 1;
    }
    if (sectors % unit || sectors < unit || sectors / unit > 4096) {
        error_report("g9001: MMC capacity (%u sectors) cannot be encoded "
                     "with 512-byte blocks; set mmc-csd-hex to override",
                     sectors);
        exit(EXIT_FAILURE);
    }

    c_size = sectors / unit - 1;
    m->csd[5] = (m->csd[5] & 0xf0) | 9;
    m->csd[6] = (m->csd[6] & 0xfc) | (c_size >> 10);
    m->csd[7] = c_size >> 2;
    m->csd[8] = (m->csd[8] & 0x3f) | ((c_size & 3) << 6);
    m->csd[9] = (m->csd[9] & 0xfc) | (mult >> 1);
    m->csd[10] = (m->csd[10] & 0x7f) | ((mult & 1) << 7);
    m->csd[14] |= BIT(5);  /* PERM_WRITE_PROTECT for this read-only image */
    m->csd[15] = g9001_mmc_identity_crc(m->csd);
}

static bool g9001_mmc_parse_identity(uint8_t *id, const char *hex)
{
    uint8_t bytes[16];
    unsigned i;

    if (strlen(hex) != sizeof(bytes) * 2) {
        return false;
    }
    for (i = 0; i < sizeof(bytes); i++) {
        int hi = g_ascii_xdigit_value(hex[2 * i]);
        int lo = g_ascii_xdigit_value(hex[2 * i + 1]);

        if (hi < 0 || lo < 0) {
            return false;
        }
        bytes[i] = (hi << 4) | lo;
    }
    memcpy(id, bytes, sizeof(bytes));
    return true;
}

static void g9001_mmc_open(G9001Mmc *m, const G9001MachineState *gms)
{
    /* Synthetic MMC identity. The optional CID/CSD properties take precedence. */
    static const uint8_t cid[16] = {
        0x01, 0x53, 0x49, 0x49, 0x47, 0x39, 0x30, 0x30,
        0x31, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
    };
    static const uint8_t csd[16] = {
        0x00, 0x2d, 0x00, 0x32, 0x13, 0x59, 0x83, 0xb9,
        0xed, 0xcf, 0xff, 0x92, 0x40, 0x40, 0x00, 0x2b,
    };
    const char *path = gms->spi_image_path;
    struct stat st;
    uint64_t sectors;

    m->fd = open(path, O_RDONLY | O_BINARY);
    if (m->fd < 0 || fstat(m->fd, &st) < 0) {
        error_report("g9001: cannot open MMC image '%s': %s", path,
                     strerror(errno));
        exit(EXIT_FAILURE);
    }
    if (st.st_size <= 0 || st.st_size % G9001_SPI_SECTOR_SIZE ||
        st.st_size > UINT32_MAX + 1ULL) {
        error_report("g9001: MMC image must contain whole 512-byte sectors "
                     "in a 32-bit byte address space");
        exit(EXIT_FAILURE);
    }
    m->sectors = st.st_size / G9001_SPI_SECTOR_SIZE;
    m->idle = true;
    memcpy(m->cid, cid, sizeof(cid));
    memcpy(m->csd, csd, sizeof(csd));
    if (g_strcmp0(gms->spi_card_type, "dict") == 0) {
        /* Serial decoded by the G9001 from sector 0 of the EDICT dump. */
        stl_be_p(m->cid + 10, 0x41003641);
    }
    m->cid[15] = g9001_mmc_identity_crc(m->cid);
    sectors = gms->mmc_capacity_mb ?
        (uint64_t)gms->mmc_capacity_mb * MiB / G9001_SPI_SECTOR_SIZE :
        m->sectors;

    if ((gms->mmc_cid_hex &&
         !g9001_mmc_parse_identity(m->cid, gms->mmc_cid_hex)) ||
        (gms->mmc_csd_hex &&
         !g9001_mmc_parse_identity(m->csd, gms->mmc_csd_hex))) {
        error_report("g9001: MMC CID/CSD must each be 32 hex digits");
        exit(EXIT_FAILURE);
    }
    if (!gms->mmc_csd_hex) {
        if (sectors < m->sectors || sectors > UINT32_MAX) {
            error_report("g9001: invalid MMC capacity for image '%s'", path);
            exit(EXIT_FAILURE);
        }
        g9001_mmc_set_csd(m, sectors);
    }
    info_report("g9001: SPI MMC image '%s' (%u sectors, read-only)",
                path, m->sectors);
}

static void g9001_mmc_queue_data(G9001Mmc *m, const uint8_t *data, size_t len)
{
    uint16_t crc = crc_ccitt_false(0, data, len);

    m->resp[m->resp_len++] = 0xff;       /* data access delay */
    m->resp[m->resp_len++] = 0xfe;
    memcpy(m->resp + m->resp_len, data, len);
    m->resp_len += len;
    stw_be_p(m->resp + m->resp_len, crc);
    m->resp_len += 2;
}

static bool g9001_mmc_queue_sector(G9001Mmc *m, uint32_t lba)
{
    uint8_t sector[G9001_SPI_SECTOR_SIZE];

    if (lba >= m->sectors ||
        pread(m->fd, sector, sizeof(sector), (off_t)lba * sizeof(sector)) !=
        sizeof(sector)) {
        return false;
    }
    g9001_mmc_queue_data(m, sector, sizeof(sector));
    return true;
}

static void g9001_mmc_command(G9001State *s)
{
    G9001Mmc *m = &s->mmc;
    unsigned op = m->cmd[0] & 0x3f;
    uint32_t arg = ldl_be_p(m->cmd + 1);
    uint32_t lba = arg / G9001_SPI_SECTOR_SIZE;
    uint8_t status = m->idle ? 1 : 0;

    m->resp_pos = 0;
    m->resp_len = 2;
    m->resp[0] = 0xff;                   /* Ncr before R1 */
    switch (op) {
    case 0:                             /* GO_IDLE_STATE */
        m->idle = true;
        m->multi_read = false;
        m->block_count = 0;
        status = 1;
        break;
    case 1:                             /* SEND_OP_COND (MMC) */
        m->idle = false;
        status = 0;
        break;
    case 9:                             /* SEND_CSD */
    case 10:                            /* SEND_CID */
        if (!m->idle) {
            g9001_mmc_queue_data(m, op == 9 ? m->csd : m->cid, 16);
        }
        break;
    case 12:                            /* STOP_TRANSMISSION */
        m->multi_read = false;
        break;
    case 13:                            /* SEND_STATUS: R2 */
        m->resp[m->resp_len++] = 0;
        break;
    case 16:                            /* SET_BLOCKLEN */
        if (arg != G9001_SPI_SECTOR_SIZE) {
            status |= 0x40;
        }
        break;
    case 17:                            /* READ_SINGLE_BLOCK */
    case 18:                            /* READ_MULTIPLE_BLOCK */
        if (!m->idle) {
            if (arg % G9001_SPI_SECTOR_SIZE ||
                !g9001_mmc_queue_sector(m, lba)) {
                status |= 0x20;
            } else {
                if (op == 18) {
                    m->blocks_left = m->block_count ? m->block_count - 1 :
                                                     UINT32_MAX;
                    m->next_lba = lba + 1;
                    m->multi_read = m->blocks_left != 0;
                    m->block_count = 0;
                }
            }
        }
        break;
    case 23:                            /* SET_BLOCK_COUNT (MMC) */
        if (!m->idle) {
            m->block_count = arg;
        }
        break;
    case 58:                            /* READ_OCR */
        stl_be_p(m->resp + m->resp_len, m->idle ? 0x00ff8000 : 0x80ff8000);
        m->resp_len += 4;
        break;
    case 59:                            /* CRC_ON_OFF, data CRC always sent */
        break;
    default:                            /* including SD-only probe CMD8 */
        status |= 0x04;
        break;
    }
    m->resp[1] = status;

    if (G9001_MACHINE(s->machine)->trace_spi) {
        info_report("g9001-mmc: CMD%u arg=0x%08x R1=0x%02x", op, arg, status);
    }
}

static uint8_t g9001_mmc_byte(G9001State *s, uint8_t out)
{
    G9001Mmc *m = &s->mmc;

    if (m->resp_pos < m->resp_len) {
        return m->resp[m->resp_pos++];
    }

    if (m->cmd_len || (out & 0xc0) == 0x40) {
        m->cmd[m->cmd_len++] = out;
        if (m->cmd_len == sizeof(m->cmd)) {
            m->cmd_len = 0;
            g9001_mmc_command(s);
        }
    } else if (m->multi_read && out == 0xff) {
        m->resp_pos = m->resp_len = 0;
        if (g9001_mmc_queue_sector(m, m->next_lba++)) {
            m->multi_read = --m->blocks_left != 0;
            return m->resp[m->resp_pos++];
        }
        m->multi_read = false;
        return 0x08;                     /* data out of range */
    }
    return 0xff;
}

static void g9001_spi_set_cs(G9001State *s, bool selected)
{
    if (s->spi.selected == selected) {
        return;
    }
    s->spi.selected = selected;
    if (s->spi.sd_bus) {
        qemu_set_irq(s->spi.sd_cs, !selected);
    }
    if (!selected) {
        s->mmc.cmd_len = 0;
        s->mmc.resp_pos = s->mmc.resp_len = 0;
        s->mmc.multi_read = false;
    }
}

static void g9001_spi_txd_write(G9001State *s, uint32_t value)
{
    G9001Spi *spi = &s->spi;
    unsigned bits = extract32(spi->ctl1, G9001_SPI_CTL1_BPT_SHIFT, 5) + 1;
    uint32_t rx = 0;
    unsigned i;

    if (!(spi->ctl1 & G9001_SPI_CTL1_ENA)) {
        return;
    }
    for (i = DIV_ROUND_UP(bits, 8); i > 0; i--) {
        unsigned shift = 8 * (i - 1);
        uint8_t out = value >> shift;
        uint8_t in = 0xff;

        if (spi->selected) {
            if (spi->sd_bus) {
                in = ssi_transfer(spi->sd_bus, out);
            } else if (s->mmc.fd >= 0) {
                in = g9001_mmc_byte(s, out);
            }
        }
        rx |= (uint32_t)in << shift;
    }
    spi->rxd = rx;
    spi->rxd_valid = true;
}

static uint32_t g9001_spi_stat(const G9001State *s)
{
    return G9001_SPI_STAT_TDEF |
           (s->spi.rxd_valid ? G9001_SPI_STAT_RDFF : 0);
}

static uint8_t g9001_spi_test_byte(G9001State *s, uint8_t value)
{
    g9001_spi_txd_write(s, value);
    return s->spi.rxd;
}

static uint8_t g9001_spi_test_command(G9001State *s, unsigned cmd, uint32_t arg)
{
    uint8_t request[6] = { 0x40 | cmd, 0, 0, 0, 0, cmd == 0 ? 0x95 : 1 };
    uint8_t response = 0xff;
    unsigned i;

    stl_be_p(request + 1, arg);
    for (i = 0; i < sizeof(request); i++) {
        g9001_spi_test_byte(s, request[i]);
    }
    for (i = 0; i < 8 && response == 0xff; i++) {
        response = g9001_spi_test_byte(s, 0xff);
    }
    return response;
}

static uint8_t g9001_spi_test_data(G9001State *s, uint8_t *data, size_t len)
{
    uint8_t token = g9001_spi_test_byte(s, 0xff);
    unsigned i;

    if (token == 0xff) {
        token = g9001_spi_test_byte(s, 0xff);
    }
    if (token == 0xfe) {
        for (i = 0; i < len; i++) {
            data[i] = g9001_spi_test_byte(s, 0xff);
        }
        g9001_spi_test_byte(s, 0xff);
        g9001_spi_test_byte(s, 0xff);
    }
    return token;
}

static void g9001_spi_selftest(G9001State *s)
{
    uint8_t cid[16] = { 0 };
    uint8_t sector[G9001_SPI_SECTOR_SIZE] = { 0 };
    uint8_t r1, token;

    if (s->mmc.fd < 0) {
        warn_report("g9001: debug-spi-test requires an MMC image");
        return;
    }
    s->spi.ctl1 = (7u << G9001_SPI_CTL1_BPT_SHIFT) | G9001_SPI_CTL1_ENA;
    g9001_spi_set_cs(s, true);
    r1 = g9001_spi_test_command(s, 0, 0);
    info_report("g9001-spi: CMD0  -> R1=0x%02x", r1);
    r1 = g9001_spi_test_command(s, 8, 0x1aa);
    info_report("g9001-spi: CMD8  -> R1=0x%02x", r1);
    r1 = g9001_spi_test_command(s, 1, 0);
    info_report("g9001-spi: CMD1  -> R1=0x%02x", r1);
    r1 = g9001_spi_test_command(s, 10, 0);
    token = g9001_spi_test_data(s, cid, sizeof(cid));
    info_report("g9001-spi: CMD10 -> R1=0x%02x token=0x%02x CID=%02x%02x%02x%02x",
                r1, token, cid[0], cid[1], cid[2], cid[3]);
    r1 = g9001_spi_test_command(s, 17, 0);
    token = g9001_spi_test_data(s, sector, sizeof(sector));
    info_report("g9001-spi: CMD17 -> R1=0x%02x token=0x%02x MBR=%02x%02x",
                r1, token, sector[510], sector[511]);
    g9001_spi_test_command(s, 0, 0);
    g9001_spi_set_cs(s, false);
    s->spi.ctl1 = 0;
    s->spi.rxd_valid = false;
}

/* ------------------------------------------------------------------------- */
/* interrupt controller + 16-bit timers                                      */
/* ------------------------------------------------------------------------- */

/*
 * Only the sources the firmware actually uses are wired up so far.  Flag and
 * enable registers share the bit layout; the ILC priority register holds two
 * 4-bit levels per byte. See E08 manual table III.2.1.1.1 for the vectors.
 */
typedef struct G9001IrqSource {
    uint16_t flag_off;
    uint16_t enable_off;
    uint16_t il_off;
    uint8_t il_shift;
    uint8_t bit;
    uint8_t vector;
    const char *name;
} G9001IrqSource;

static const G9001IrqSource g9001_irq_sources[] = {
    { G9001_IO_INT_FDMA, 0x0271, 0x0263, 0, BIT(0), 22, "HSDMA0" },
    { G9001_IO_INT_FK01_FP03, G9001_IO_INT_EK01_EP03,
      G9001_IO_INT_PK01L, 0, BIT(4), 20, "FPK0" },
    { G9001_IO_INT_FK01_FP03, G9001_IO_INT_EK01_EP03,
      G9001_IO_INT_PK01L, 4, BIT(5), 21, "FPK1" },
    { G9001_IO_INT_F16T01, G9001_IO_INT_E16T01, 0x0266, 0, 0x04, 30, "16TM0B" },
    { G9001_IO_INT_F16T01, G9001_IO_INT_E16T01, 0x0266, 0, 0x08, 31, "16TM0A" },
    { G9001_IO_INT_F16T45, G9001_IO_INT_E16T45, 0x0268, 0, 0x04, 46, "16TM4B" },
    { G9001_IO_INT_F16T45, G9001_IO_INT_E16T45, 0x0268, 0, 0x08, 47, "16TM4A" },
    { G9001_IO_INT_F16T45, G9001_IO_INT_E16T45, 0x0268, 4, 0x40, 50, "16TM5B" },
    { G9001_IO_INT_F16T45, G9001_IO_INT_E16T45, 0x0268, 4, 0x80, 51, "16TM5A" },
    { G9001_IO_INT_FRTC, G9001_IO_INT_ERTC, G9001_IO_INT_PRTC, 0,
      G9001_IO_INT_RTC_BIT, 65, "RTC" },
};

static const struct {
    uint16_t base;
    uint16_t flag;
    uint8_t shift;
} g9001_t16_regs[] = {
    [G9001_T16_0_INDEX] = { G9001_IO_T16_0CA, G9001_IO_INT_F16T01, 0 },
    { G9001_IO_T16_4CA, G9001_IO_INT_F16T45, 0 },
    [G9001_T16_5_INDEX] = { G9001_IO_T16_5CA, G9001_IO_INT_F16T45, 4 },
};

static int g9001_t16_index(hwaddr off)
{
    for (unsigned i = 0; i < ARRAY_SIZE(g9001_t16_regs); i++) {
        uint16_t base = g9001_t16_regs[i].base;

        if (off >= base && off < base + G9001_T16_REGS) {
            return i;
        }
    }
    return -1;
}

static void g9001_update_irq(G9001State *s)
{
    unsigned i;
    int best_level = 0;
    uint8_t best_vector = 0;
    bool found = false;

    for (i = 0; i < ARRAY_SIZE(g9001_irq_sources); i++) {
        const G9001IrqSource *src = &g9001_irq_sources[i];
        uint8_t flags = s->io[src->flag_off];
        uint8_t enables = s->io[src->enable_off];
        unsigned level;

        if (!(flags & src->bit) || !(enables & src->bit)) {
            continue;
        }
        level = (s->io[src->il_off] >> src->il_shift) & 0x7;
        if (!found || level > (unsigned)best_level) {
            found = true;
            best_level = level;
            best_vector = src->vector;
        }
    }

    if (s->cpu == NULL) {
        return;
    }
    if (!found) {
        s1c33_cpu_set_irq(CPU(s->cpu), false, 0, 0);
        s->irq_active = false;
        return;
    }
    if (s->trace_irq && (!s->irq_active || s->irq_vector != best_vector ||
                         s->irq_prio != best_level)) {
        info_report("g9001-irq: vector=%u level=%u pc=0x%08x", best_vector,
                    best_level, g9001_current_pc());
    }
    s->irq_active = true;
    s->irq_vector = best_vector;
    s->irq_prio = best_level;
    s1c33_cpu_set_irq(CPU(s->cpu), true, best_vector, best_level);
}

static uint32_t g9001_t16_input_hz(G9001State *s, unsigned index)
{
    /* E08 manual IV.1.8.3: timer input is the divided MCLK. */
    static const uint16_t timer_div[] = { 1, 2, 4, 16, 64, 256, 1024, 4096 };
    static const uint8_t osc3_div[] = { 1, 2, 4, 8, 16, 32, 1, 1 };
    uint8_t clock = s->io[index == G9001_T16_5_INDEX ?
                         G9001_IO_T16_5CLKCTL : G9001_IO_T16_0CLKCTL];
    uint8_t clock_div = s->io[G9001_IO_CMU_CLKCNTL + 1];
    unsigned source = extract32(s->io[G9001_IO_CMU_CLKCNTL], 2, 2);
    uint32_t mclk_hz = 48000000;

    if (index != G9001_T16_0_INDEX && index != G9001_T16_5_INDEX) {
        return s->t16_hz ?: 32768;
    }
    if (!(clock & BIT(3))) {
        return 0;
    }
    if (s->t16_hz) {
        return s->t16_hz;
    }
    /* The firmware's debounce setup uses 48 MHz for the active PLL clock. */
    if (source == 1) {
        mclk_hz = 32768;
    } else if (source != 3) {
        mclk_hz /= osc3_div[clock_div & 7];
    }
    mclk_hz >>= extract32(clock_div, 4, 1);
    return mclk_hz / timer_div[clock & 7];
}

static uint32_t g9001_t16_0_compare_a(const G9001T16 *t)
{
    return (t->ctl & BIT(6)) ? t->ca / 2 : t->ca;
}

/* Advance the timer counter by the time elapsed since the last update. */
static void g9001_t16_advance(G9001State *s, unsigned index)
{
    G9001T16 *t = &s->t16[index];
    uint8_t *flags = &s->io[g9001_t16_regs[index].flag];
    uint64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint64_t rate_ns, counts;

    if (!t->running || (t->ctl & BIT(3)) || now <= t->last_ns) {
        t->last_ns = now;
        return;
    }
    rate_ns = (now - t->last_ns) * g9001_t16_input_hz(s, index) + t->frac;
    counts = rate_ns / NANOSECONDS_PER_SECOND;
    t->frac = rate_ns % NANOSECONDS_PER_SECOND;
    t->last_ns = now;

    if (index == G9001_T16_0_INDEX && counts) {
        uint32_t period = (uint32_t)t->cb + 1;
        uint32_t compare_a = g9001_t16_0_compare_a(t);
        uint32_t counter = t->counter;
        uint32_t to_b = counter <= t->cb ? period - counter :
                        UINT16_MAX + 1u - counter + period;
        uint32_t to_a = compare_a >= counter ? compare_a + 1 - counter :
                        to_b + compare_a + 1;

        if (compare_a <= t->cb && counts >= to_a) {
            *flags |= BIT(3);
        }
        if (counts >= to_b) {
            *flags |= BIT(2);
            t->counter = (counts - to_b) % period;
        } else {
            t->counter += counts;
        }
        return;
    }

    while (counts-- > 0) {
        t->counter++;
        if (t->counter == t->ca) {
            *flags |= BIT(3 + g9001_t16_regs[index].shift);
        }
        if (t->counter == t->cb) {
            *flags |= BIT(2 + g9001_t16_regs[index].shift);
            t->counter = 0;
        }
    }
}

static void g9001_t16_schedule(G9001State *s)
{
    G9001T16 *t = &s->t16[G9001_T16_0_INDEX];
    uint8_t enables = s->io[G9001_IO_INT_E16T01];
    uint32_t hz = g9001_t16_input_hz(s, G9001_T16_0_INDEX);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t deadline = now + SCALE_MS;

    if (t->running && !(t->ctl & BIT(3)) && hz && (enables & 0x0c)) {
        uint32_t to_b = t->counter <= t->cb ? t->cb + 1u - t->counter :
                        UINT16_MAX + 1u - t->counter + t->cb + 1u;
        uint32_t ticks = enables & BIT(2) ? to_b : UINT32_MAX;
        uint32_t compare_a = g9001_t16_0_compare_a(t);

        if ((enables & BIT(3)) && compare_a <= t->cb) {
            uint32_t to_a = compare_a >= t->counter ?
                            compare_a + 1 - t->counter : to_b + compare_a + 1;
            ticks = MIN(ticks, to_a);
        }
        if (ticks != UINT32_MAX) {
            int64_t next = t->last_ns +
                DIV_ROUND_UP(ticks * (uint64_t)NANOSECONDS_PER_SECOND - t->frac,
                             hz);
            deadline = MIN(deadline, next);
        }
    }
    timer_mod_anticipate_ns(s->t16_timer, deadline);
}

static void g9001_t16_write(G9001State *s, unsigned index, hwaddr off, uint8_t v)
{
    G9001T16 *t = &s->t16[index];
    uint16_t base = g9001_t16_regs[index].base;

    g9001_t16_advance(s, index);
    s->io[off] = v;
    switch ((off - base) & ~1u) {
    case 0:
        t->ca = lduw_le_p(&s->io[base]);
        break;
    case G9001_T16_CB:
        t->cb = lduw_le_p(&s->io[base + G9001_T16_CB]);
        break;
    case G9001_T16_TC:
        t->counter = deposit32(t->counter, (off & 1) * 8, 8, v);
        break;
    case G9001_T16_CTL:
        t->ctl = s->io[base + G9001_T16_CTL];
        if (t->ctl & BIT(1)) {
            t->counter = 0;
            t->frac = 0;
        }
        t->ctl &= ~BIT(1);
        s->io[base + G9001_T16_CTL] = t->ctl;
        t->running = t->ctl & BIT(0);
        break;
    }
    g9001_update_irq(s);
}

static void g9001_t16_cb(void *opaque)
{
    G9001State *s = opaque;
    G9001MachineState *gms = G9001_MACHINE(s->machine);

    for (unsigned i = 0; i < ARRAY_SIZE(s->t16); i++) {
        g9001_t16_advance(s, i);
    }
    g9001_update_irq(s);
    /*
     * Diagnostic: keep the loader's idle event flag raised so its
     * `while (!event) halt;` loop never blocks, and we can see what the rest
     * of the boot does.
     */
    if (gms->debug_force_event && s->sdram_ptr != NULL) {
        s->area7_ptr[G9001_FLAG_EVENT - G9001_AREA7_BASE] = 1;
        s->area7_ptr[G9001_FLAG_PHASE - G9001_AREA7_BASE] = 2;
    }
    g9001_t16_schedule(s);
}

/* ------------------------------------------------------------------------- */
/* I/O register window                                                       */
/* ------------------------------------------------------------------------- */

/*
 * Minimal HSDMA: the guest programs count/source/destination and a start bit;
 * we perform the block move synchronously.  Source or destination may be the
 * card window, in which case reading it pops one byte from the NAND stream.
 */
static void g9001_hsdma_run_ch2(G9001State *s)
{
    uint32_t count = lduw_le_p(&s->io[G9001_IO_HS2_CNT]);
    uint32_t src = ldl_le_p(&s->io[G9001_IO_HS2_SADR]);
    uint32_t dst = ldl_le_p(&s->io[G9001_IO_HS2_DADR]);
    uint8_t *buf;
    uint32_t i;

    if (count == 0) {
        return;
    }
    s->io[G9001_IO_HS2_EN] &= ~BIT(0);
    s->io[G9001_IO_HS2_TF] &= ~BIT(0);
    buf = g_malloc(count);
    s->hsdma_last_ptr = s->nand.data_ptr;
    if (src >= G9001_CARD11_BASE &&
        src < G9001_CARD11_BASE + G9001_CARD11_SIZE) {
        for (i = 0; i < count; i++) {
            buf[i] = g9001_card_read_win(s, G9001_CARD_WIN_11,
                                         (hwaddr)(src - G9001_CARD11_BASE) + i,
                                         1);
        }
    } else if (src >= G9001_CARD4_BASE &&
               src < G9001_CARD4_BASE + G9001_CARD4_SIZE) {
        for (i = 0; i < count; i++) {
            buf[i] = g9001_card_read_win(s, G9001_CARD_WIN_4,
                                         (hwaddr)(src - G9001_CARD4_BASE) + i,
                                         1);
        }
    } else {
        for (i = 0; i < count; i++) {
            buf[i] = address_space_ldub(&address_space_memory,
                                        (hwaddr)src + i,
                                        MEMTXATTRS_UNSPECIFIED, NULL);
        }
    }
    address_space_write(&address_space_memory, (hwaddr)dst,
                        MEMTXATTRS_UNSPECIFIED, buf, count);
    stw_le_p(&s->io[G9001_IO_HS2_CNT], 0);
    s->io[G9001_IO_INT_FDMA] |= G9001_HS2_BIT;
    s->hsdma_copies++;
    if (s->trace_io) {
        info_report("g9001-hsdma: copy %u bytes 0x%08x -> 0x%08x (row=%u col=%u ptr %u->%u phase=%d) head=%02x %02x %02x %02x %02x %02x %02x %02x",
                    count, src, dst, s->nand.row, s->nand.col,
                    (unsigned)s->hsdma_last_ptr, (unsigned)s->nand.data_ptr,
                    (int)s->nand.phase,
                    count > 3 ? buf[0] : 0xff, count > 3 ? buf[1] : 0xff,
                    count > 3 ? buf[2] : 0xff, count > 3 ? buf[3] : 0xff,
                    count > 7 ? buf[4] : 0xff, count > 7 ? buf[5] : 0xff,
                    count > 7 ? buf[6] : 0xff, count > 7 ? buf[7] : 0xff);
    }
    g_free(buf);
}

/* E08 advanced-mode dual-address successive transfers, used by the loader. */
static void g9001_hsdma_run_ch3(G9001State *s)
{
    uint16_t control = lduw_le_p(&s->io[G9001_IO_HS3_CTL]);
    uint8_t src_control = s->io[G9001_IO_HS3_SCTL];
    uint8_t dst_control = s->io[G9001_IO_HS3_DCTL];
    uint8_t advanced = s->io[G9001_IO_HS3_ADV];
    uint32_t src = ldl_le_p(&s->io[G9001_IO_HS3_SADR]);
    uint32_t dst = ldl_le_p(&s->io[G9001_IO_HS3_DADR]);
    uint32_t count = lduw_le_p(&s->io[G9001_IO_HS3_CNT]) |
                     ((uint32_t)(control & 0xff) << 16);
    unsigned unit_size = advanced & BIT(0) ? 4 : src_control & BIT(6) ? 2 : 1;
    unsigned src_mode = extract32(src_control, 4, 2);
    unsigned dst_mode = extract32(dst_control, 4, 2);
    static const int address_step[] = { 0, -1, 1, 1 };
    int src_step = advanced & BIT(4) ? -1 : address_step[src_mode];
    int dst_step = advanced & BIT(5) ? -1 : address_step[dst_mode];
    uint8_t data[4] = { 0 };

    if (!(s->io[G9001_IO_HS_MODE] & BIT(0)) || !(control & BIT(15)) ||
        (dst_control >> 6) != 1) {
        qemu_log_mask(LOG_UNIMP, "g9001-hsdma: unsupported channel 3 mode\n");
        return;
    }

    if (count == 0) {
        count = 1u << 24;
    }
    s->io[G9001_IO_HS3_EN] &= ~BIT(0);
    s->io[G9001_IO_HS3_TF] &= ~BIT(0);
    if (s->trace_io) {
        info_report("g9001-hsdma: ch3 copy %u x %u bytes 0x%08x -> 0x%08x",
                    count, unit_size, src, dst);
    }
    for (uint32_t i = 0; i < count; i++) {
        address_space_read(&address_space_memory, src, MEMTXATTRS_UNSPECIFIED,
                           data, unit_size);
        address_space_write(&address_space_memory, dst, MEMTXATTRS_UNSPECIFIED,
                            data, unit_size);
        src += src_step * (int)unit_size;
        dst += dst_step * (int)unit_size;
    }

    if (src_mode != 2 && !(advanced & BIT(4))) {
        stl_le_p(&s->io[G9001_IO_HS3_SADR], src);
    }
    if (dst_mode != 2 && !(advanced & BIT(5))) {
        stl_le_p(&s->io[G9001_IO_HS3_DADR], dst);
    }
    stw_le_p(&s->io[G9001_IO_HS3_CNT], 0);
    stw_le_p(&s->io[G9001_IO_HS3_CTL], control & 0xff00);
    s->io[G9001_IO_INT_FDMA] |= G9001_HS3_BIT;
    s->hsdma_copies++;
}

/*
 * Area 1 normally contains the Epson MP3 BIOS. Supply its seven documented
 * entry points. HWMP3.DLL's callback bridge uses r6/r7 for arguments and
 * r4 for the result. The stubs hand the encoded bytes to the host player.
 */
static void g9001_mp3_install(G9001State *s)
{
    uint8_t *area = memory_region_get_ram_ptr(&s->area1);
    uint8_t *vector = area + G9001_MP3_VECTOR - G9001_AREA1_BASE;
    uint8_t *rom = area + G9001_MP3_ROM - G9001_AREA1_BASE;
    static const uint16_t play[] = {
        /* Preserve r0-r8 and begin a clip. */
        0x0208, 0xc006, 0xc0fc, 0x6c4b, 0x3cbc,
        /* Read the transfer function, destination (r6) and length (r7). */
        0xc006, 0xc0fc, 0x6c8b, 0x30ba, 0x680a, 0x1810, 0x2eab,
        0xc006, 0xc0fc, 0x6cc6, 0x3066,
        0xc006, 0xc0fc, 0x6d07, 0x3077,
        /* Call TransferData, submit the returned byte count (r4), repeat. */
        0x060b, 0xc006, 0xc0fc, 0x6d4b, 0x3cb4, 0x1eec,
        /* Notify Event(MP3DEC_FILE_END) when the clip is complete. */
        0xc006, 0xc0fc, 0x6d8b, 0x30bb, 0x680b, 0x1803, 0x6ca6, 0x060b,
        /* Return the BIOS result in r10. */
        0xc006, 0xc0fc, 0x6c0b, 0x30ba, 0x0248, 0x0640,
    };
    unsigned i;

    for (i = 0; i < 7; i++) {
        uint32_t entry = i * 12;
        uint8_t *stub = rom + entry;

        if (i == 2 || i == 6) { /* Start and Resync share the transfer loop. */
            entry = 7 * 12;
        } else {
            /*
             * xld.w r11, 0x303f40 + i*4; store argument; load r10; ret.
             * HWMP3.DLL's BIOS bridge passes the Open parameter in r6.
             */
            stw_le_p(stub + 0, 0xc006);
            stw_le_p(stub + 2, 0xc0fd);
            stw_le_p(stub + 4, 0x6c0b + (i << 6));
            stw_le_p(stub + 6, i == 0 ? 0x3cb6 : 0x3cbc);
            stw_le_p(stub + 8, 0x30ba);
            stw_le_p(stub + 10, 0x0640);
        }
        stl_le_p(vector + i * 4, G9001_MP3_ROM + entry);
    }
    for (i = 0; i < ARRAY_SIZE(play); i++) {
        stw_le_p(rom + 7 * 12 + i * 2, play[i]);
    }
    s->mp3.clip = g_byte_array_new();
}

static const uint8_t *g9001_mp3_sdram(G9001State *s, uint32_t addr, size_t len)
{
    if (addr < G9001_SDRAM_BASE ||
        (uint64_t)addr - G9001_SDRAM_BASE + len > s->machine->ram_size) {
        return NULL;
    }
    return s->sdram_ptr + (addr - G9001_SDRAM_BASE);
}

static void g9001_audio_player_exited(GPid pid, int status, gpointer opaque)
{
    char *path = opaque;
    g_autoptr(GError) error = NULL;

    if (!g_spawn_check_exit_status(status, &error)) {
        warn_report("g9001: audio player exited: %s", error->message);
    }
    g_unlink(path);
    g_free(path);
    g_spawn_close_pid(pid);
}

static void g9001_play_clip(const char *player, const char *output,
                            const char *format, const uint8_t *data, size_t len)
{
    g_autoptr(GError) error = NULL;
    g_autofree char *path = NULL;
    GPid pid;
    int fd;
    ssize_t written;
    const char *argv[] = {
        player, "-autoexit", "-nodisp", "-loglevel", "error",
        "-f", format, NULL, NULL,
    };

    if (output &&
        !g_file_set_contents(output, (const char *)data, len, &error)) {
        warn_report("g9001: cannot save %s audio: %s", format, error->message);
        g_clear_error(&error);
    }
    if (!player) {
        return;
    }
    fd = g_file_open_tmp("qemu-g9001-audio-XXXXXX", &path, &error);
    if (fd < 0) {
        warn_report("g9001: cannot create audio file: %s", error->message);
        return;
    }
    written = qemu_write_full(fd, data, len);
    close(fd);
    argv[7] = path;
    if (written == len &&
        g_spawn_async(NULL, (char **)argv, NULL,
                      G_SPAWN_SEARCH_PATH | G_SPAWN_DO_NOT_REAP_CHILD,
                      NULL, NULL, &pid, &error)) {
        g_child_watch_add(pid, g9001_audio_player_exited, g_steal_pointer(&path));
    } else {
        warn_report("g9001: cannot play %s audio: %s", format,
                    error ? error->message : "cannot write audio file");
        g_unlink(path);
    }
}

static void g9001_beep_play(G9001MachineState *gms, const G9001Beep *beep,
                            int64_t now)
{
    uint64_t ns = MIN(now - beep->start_ns,
                      G9001_BEEP_MAX_SECONDS * (int64_t)NANOSECONDS_PER_SECOND);
    unsigned samples = ns * G9001_BEEP_RATE / NANOSECONDS_PER_SECOND;
    const uint8_t header[] = {
        'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E',
        'f', 'm', 't', ' ', 16, 0, 0, 0, 1, 0, 1, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 8, 0,
        'd', 'a', 't', 'a', 0, 0, 0, 0,
    };
    unsigned padding = samples & 1;
    g_autofree uint8_t *wav = NULL;

    if (!samples) {
        return;
    }
    wav = g_malloc(sizeof(header) + samples + padding);
    memcpy(wav, header, sizeof(header));
    stl_le_p(wav + 4, sizeof(header) - 8 + samples + padding);
    stl_le_p(wav + 24, G9001_BEEP_RATE);
    stl_le_p(wav + 28, G9001_BEEP_RATE);
    stl_le_p(wav + 40, samples);
    for (unsigned i = 0; i < samples; i++) {
        uint64_t half_ticks = (uint64_t)i * 2 * beep->clock_hz / G9001_BEEP_RATE;
        bool high = half_ticks % beep->period_half_ticks >= beep->low_half_ticks;

        wav[sizeof(header) + i] = high != beep->inverted ? 160 : 96;
    }
    if (padding) {
        wav[sizeof(header) + samples] = 0;
    }
    g9001_play_clip(gms->audio_player, gms->beep_output, "wav", wav,
                    sizeof(header) + samples + padding);
}

/* Playback timing for the 32-bit stereo HSDMA0 -> I2S mode. The audio
 * capture records PCM sent to the codec, before its analog controls. */
static void g9001_pcm_finish(G9001State *s)
{
    G9001MachineState *gms = G9001_MACHINE(qdev_get_machine());
    static const uint8_t header[44] = {
        'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E',
        'f', 'm', 't', ' ', 16, 0, 0, 0, 1, 0, 2, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 4, 0, 16, 0,
        'd', 'a', 't', 'a', 0, 0, 0, 0,
    };
    GByteArray *clip = s->pcm_clip;
    g_autofree uint8_t *wav = NULL;

    if (!clip || !clip->len) {
        return;
    }
    wav = g_malloc(sizeof(header) + clip->len);
    memcpy(wav, header, sizeof(header));
    stl_le_p(wav + 4, sizeof(header) - 8 + clip->len);
    stl_le_p(wav + 24, s->pcm_rate);
    stl_le_p(wav + 28, s->pcm_rate * 4);
    stl_le_p(wav + 40, clip->len);
    memcpy(wav + sizeof(header), clip->data, clip->len);
    g9001_play_clip(gms->audio_player, gms->pcm_output, "wav", wav,
                    sizeof(header) + clip->len);
    g_byte_array_set_size(clip, 0);
}

static void g9001_pcm_done(void *opaque)
{
    G9001State *s = opaque;
    unsigned frames = lduw_le_p(&s->io[0x1120]);
    uint32_t addr = ldl_le_p(&s->io[0x1164]);
    uint8_t block[1024];

    /* DMA can complete while P04–P07 are still GPIO. Capture only PCM
     * routed to the codec by all four pin functions and I2SOUTEN. */
    if (s->pcm_clip && s->pcm_clip->len < 4 * MiB &&
        s->io[0x03a1] == 0xaa && (s->io[0x1c00] & 0x40)) {
        for (unsigned done = 0; done < frames;) {
            unsigned count = MIN(frames - done, sizeof(block) / 4);

            address_space_read(&address_space_memory, addr + done * 4,
                               MEMTXATTRS_UNSPECIFIED, block, count * 4);
            for (unsigned i = 0; i < count; i++) {
                uint32_t stereo = ldl_le_p(block + i * 4);
                stl_le_p(block + i * 4, (stereo >> 16) | (stereo << 16));
            }
            g_byte_array_append(s->pcm_clip, block, count * 4);
            done += count;
        }
    }
    stl_le_p(&s->io[0x1164], addr + frames * 4);
    stw_le_p(&s->io[0x1120], 0);
    s->io[0x112c] = 0;
    s->io[0x1c14] = 1;
    s->io[G9001_IO_INT_FDMA] |= BIT(0);
    g9001_update_irq(s);
}

static void g9001_pcm_arm(G9001State *s)
{
    unsigned frames = lduw_le_p(&s->io[0x1120]);

    if (!(s->io[0x112c] & 1) || !(s->io[0x1c0c] & 1) ||
        (s->io[0x0298] & 15) != 9 || !(s->io[0x1162] & 1) ||
        !(s->io[0x1123] & 0x80) ||
        ldl_le_p(&s->io[0x1168]) != 0x301c20 || !frames) {
        timer_del(s->pcm_timer);
        return;
    }
    if ((s->io[0x1c04] == 20 && s->io[0x1c08] == 3) ||
        (s->io[0x1c04] == 13 && s->io[0x1c08] == 5)) {
        /* Stock AUDIO.DLL and codec PLL presets for the same WAV rate. */
        s->pcm_rate = 11025;
    } else {
        s->pcm_rate = 48000000 / ((s->io[0x1c04] & 63) + 1) /
                      (64 * ((s->io[0x1c08] & 7) + 1));
    }
    s->io[0x1c14] = 0;
    timer_mod(s->pcm_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              (uint64_t)frames * NANOSECONDS_PER_SECOND / s->pcm_rate);
}

/* P1.0 is the board's TM0 buzzer output, independent of host key events. */
static void g9001_beep_update(G9001State *s)
{
    G9001MachineState *gms = G9001_MACHINE(s->machine);
    G9001T16 *t = &s->t16[G9001_T16_0_INDEX];
    G9001Beep *beep = &s->beep;
    uint32_t hz = 0;
    unsigned period = 2u * (t->cb + 1u);
    unsigned low = t->ctl & BIT(6) ? MAX(2, t->ca) : 2u * (t->ca + 1u);
    bool inverted = t->ctl & BIT(4);
    int64_t now;

    if (!gms->audio_player && !gms->beep_output) {
        return;
    }
    if (t->running && (t->ctl & BIT(2)) && !(t->ctl & BIT(3)) &&
        (s->io[G9001_IO_P1_03_CFP] & 3) == 1 && low < period) {
        hz = g9001_t16_input_hz(s, G9001_T16_0_INDEX);
    }
    if (hz == beep->clock_hz && (!hz ||
        (period == beep->period_half_ticks && low == beep->low_half_ticks &&
         inverted == beep->inverted))) {
        return;
    }
    now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (beep->clock_hz) {
        g9001_beep_play(gms, beep, now);
    }
    *beep = (G9001Beep) {
        .start_ns = now,
        .clock_hz = hz,
        .period_half_ticks = period,
        .low_half_ticks = low,
        .inverted = inverted,
    };
}

static void g9001_mp3_open(G9001State *s, uint32_t addr)
{
    G9001Mp3 *mp3 = &s->mp3;
    const uint8_t *params = g9001_mp3_sdram(s, addr, 32);

    mp3->transfer = 0;
    mp3->status = -11; /* MP3DEC_ERR_INVALID_PARAM */
    if (!params) {
        qemu_log_mask(LOG_GUEST_ERROR, "g9001 MP3: invalid params %#x\n", addr);
        return;
    }
    mp3->buffer = ldl_le_p(params + 4);
    mp3->size = ldl_le_p(params + 8);
    mp3->event = ldl_le_p(params + 28);
    if (mp3->size >= 4096 && mp3->size <= G9001_MP3_CLIP_LIMIT &&
        g9001_mp3_sdram(s, mp3->buffer, mp3->size)) {
        mp3->transfer = ldl_le_p(params + 24);
        mp3->status = 0;
    }
    qemu_log_mask(LOG_GUEST_ERROR,
                  "g9001 MP3: open %#x buffer=%#x size=%u transfer=%#x event=%#x result=%d\n",
                  addr, mp3->buffer, mp3->size, mp3->transfer,
                  mp3->event, mp3->status);
}

/* HWMP3.DLL pads its transfer buffers with this encoded silence frame. */
static void g9001_mp3_trim_padding(GByteArray *clip)
{
    static const uint8_t padding_header[] = {
        0xff, 0xf3, 0x98, 0x64, 0x00, 0x00, 0x00, 0x01,
        0xa4, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03,
        0x48, 0x00, 0x00, 0x00, 0x00, 'L', 'A', 'M', 'E',
        '3', '.', '9', '6', '.', '1',
    };
    unsigned i;

    for (i = 0; i + sizeof(padding_header) <= clip->len; i++) {
        if (memcmp(clip->data + i, padding_header, sizeof(padding_header)) == 0) {
            g_byte_array_set_size(clip, i);
            return;
        }
    }
}

static void g9001_mp3_submit(G9001State *s, uint32_t size)
{
    G9001Mp3 *mp3 = &s->mp3;

    if (!mp3->collecting) {
        return;
    }
    qemu_log_mask(LOG_GUEST_ERROR, "g9001 MP3: transfer=%u\n", size);
    if (size > mp3->size || size > G9001_MP3_CLIP_LIMIT - mp3->clip->len) {
        mp3->status = -11;
        mp3->collecting = false;
        return;
    }
    if (size) {
        g_byte_array_append(mp3->clip, g9001_mp3_sdram(s, mp3->buffer, size),
                            size);
    }
    if (size < mp3->size) {
        mp3->collecting = false;
        g9001_mp3_trim_padding(mp3->clip);
        if (mp3->clip->len) {
            G9001MachineState *gms = G9001_MACHINE(s->machine);

            g9001_play_clip(gms->audio_player, gms->audio_output, "mp3",
                            mp3->clip->data, mp3->clip->len);
        } else {
            mp3->status = -1; /* MP3DEC_ERR_CANT_FIND_SYNC */
        }
    }
}

static uint32_t g9001_mp3_read(G9001Mp3 *mp3, unsigned offset)
{
    switch (offset) {
    case 0x08:
        return mp3->collecting ? mp3->transfer : 0;
    case 0x0c:
        return mp3->buffer;
    case 0x10:
        return mp3->size;
    case 0x18:
        return mp3->status == 0 ? mp3->event : 0;
    default:
        return mp3->status;
    }
}

static void g9001_mp3_write(G9001State *s, unsigned offset, uint32_t value)
{
    G9001Mp3 *mp3 = &s->mp3;

    switch (offset) {
    case 0x04:
        g_byte_array_set_size(mp3->clip, 0);
        mp3->collecting = mp3->transfer != 0;
        mp3->status = mp3->collecting ? 0 : -10; /* MP3DEC_ERR_NOT_OPEN */
        break;
    case 0x14:
        g9001_mp3_submit(s, value);
        break;
    case 0x40:
        g9001_mp3_open(s, value);
        break;
    case 0x44: /* Close */
        mp3->transfer = 0;
        mp3->event = 0;
        /* fall through */
    case 0x4c: /* Stop */
        mp3->collecting = false;
        mp3->status = 0;
        break;
    default: /* Pause and Resume are available during hardware streaming. */
        mp3->status = -12; /* MP3DEC_ERR_INVALID_COMMAND */
        break;
    }
}

#define G9001_RTC_INTSTAT 0x1900
#define G9001_RTC_INTMODE 0x1904
#define G9001_RTC_CTRL 0x1908
#define G9001_RTC_ACCESS 0x190c
#define G9001_RTC_SEC 0x1910
#define G9001_RTC_MIN 0x1914
#define G9001_RTC_WEEK 0x1928

#define G9001_RTC_PENDING BIT(0)
#define G9001_RTC_INT_ENABLE BIT(0)
#define G9001_RTC_INT_LEVEL BIT(1)
#define G9001_RTC_COUNTER_STOP (BIT(0) | BIT(1)) /* RTCRST or RTCSTP */

static unsigned g9001_rtc_bcd(unsigned value)
{
    return ((value / 10) << 4) | (value % 10);
}

static unsigned g9001_rtc_binary(unsigned value)
{
    return (value >> 4) * 10 + (value & 15);
}

static void g9001_rtc_store(G9001State *s, const struct tm *date)
{
    uint8_t *r = s->io + G9001_RTC_SEC;
    unsigned hour = date->tm_hour;

    r[0] = g9001_rtc_bcd(date->tm_sec);
    r[4] = g9001_rtc_bcd(date->tm_min);
    if (s->io[G9001_RTC_CTRL] & 0x10) {
        r[8] = g9001_rtc_bcd(hour);
    } else {
        r[8] = g9001_rtc_bcd(hour % 12 ?: 12) | (hour >= 12 ? 0x40 : 0);
    }
    r[12] = g9001_rtc_bcd(date->tm_mday);
    r[16] = g9001_rtc_bcd(date->tm_mon + 1);
    r[20] = g9001_rtc_bcd(date->tm_year % 100);
    r[24] = date->tm_wday;
}

/* E08 calendar counters tick with virtual time. HOLD exposes one snapshot. */
static void g9001_rtc_update(G9001State *s)
{
    const uint8_t *r = s->io + G9001_RTC_SEC;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t elapsed = (now - s->rtc_tick_ns) / NANOSECONDS_PER_SECOND;
    struct tm date = { 0 };
    time_t before, after;
    unsigned hour;

    if (s->io[G9001_RTC_CTRL] & G9001_RTC_COUNTER_STOP) {
        s->rtc_tick_ns = now;
        return;
    }
    if (elapsed <= 0 || (s->io[G9001_RTC_ACCESS] & 1)) {
        return;
    }
    s->rtc_tick_ns += elapsed * NANOSECONDS_PER_SECOND;
    date.tm_sec = g9001_rtc_binary(r[0] & 0x7f);
    date.tm_min = g9001_rtc_binary(r[4] & 0x7f);
    hour = g9001_rtc_binary(r[8] & 0x3f);
    if (!(s->io[G9001_RTC_CTRL] & 0x10)) {
        hour = hour % 12 + ((r[8] & 0x40) ? 12 : 0);
    }
    date.tm_hour = hour;
    date.tm_mday = g9001_rtc_binary(r[12] & 0x3f);
    date.tm_mon = (int)g9001_rtc_binary(r[16] & 0x1f) - 1;
    date.tm_year = 100 + g9001_rtc_binary(r[20]);
    if (date.tm_mday < 1 || date.tm_mon < 0 || date.tm_mon > 11) {
        return;
    }
    before = timegm(&date);
    after = before + elapsed;
    if (gmtime_r(&after, &date)) {
        g9001_rtc_store(s, &date);
    }
}

static bool g9001_rtc_held(G9001State *s)
{
    return (s->io[G9001_RTC_INTMODE] & G9001_RTC_INT_LEVEL) &&
           (s->io[G9001_RTC_INTSTAT] & G9001_RTC_PENDING);
}

static void g9001_rtc_update_irq(G9001State *s, bool tick)
{
    uint8_t mode = s->io[G9001_RTC_INTMODE];
    bool enabled = mode & G9001_RTC_INT_ENABLE;
    bool level_mode = mode & G9001_RTC_INT_LEVEL;
    bool asserted = g9001_rtc_held(s);
    bool strict_sleep = s->cpu && !s->cpu->slp_as_nop;
    bool wake_wait = strict_sleep &&
                     (s->io[G9001_IO_CMU_OPT] & G9001_CMU_WAKEUPWT);
    bool sleeping = strict_sleep && s->cpu->env.in_sleep &&
                    (wake_wait || s->cpu->cmu_auto_sleep);
    bool can_wake = wake_wait && enabled &&
                    (s->io[G9001_IO_INT_ERTC] & G9001_IO_INT_RTC_BIT);

    /*
     * The clockless ITC cannot latch an edge. The CMU still sees it
     * until clock supply restarts. A held level survives that restart.
     */
    if (enabled && (sleeping ? can_wake && asserted : tick || asserted)) {
        s->io[G9001_IO_INT_FRTC] |= G9001_IO_INT_RTC_BIT;
    }
    g9001_update_irq(s);
    if (strict_sleep) {
        s1c33_cpu_set_cmu_wake(CPU(s->cpu),
                                sleeping && can_wake && tick && !level_mode,
                                can_wake && asserted);
    }
}

/* OSC, before MCLKDIV, clocks the stabilization counter (E08 III.1.14). */
static uint32_t g9001_cmu_selected_hz(G9001State *s)
{
    static const uint8_t osc3_div[] = { 1, 2, 4, 8, 16, 32, 1, 1 };
    uint32_t clock = ldl_le_p(&s->io[G9001_IO_CMU_CLKCNTL]);
    unsigned source = extract32(clock, 2, 2);
    uint32_t pll = s->io[G9001_IO_CMU_PLL];
    unsigned pll_div = extract32(clock, 20, 4);

    if (source == 1) {
        return (clock & G9001_CMU_SOSC1) ? G9001_OSC1_HZ : 0;
    }
    if (!(clock & G9001_CMU_SOSC3)) {
        return 0;
    }
    if (source == 3) {
        return (pll & G9001_CMU_PLLPOWR) ?
               G9001_OSC3_HZ * (1 + extract32(pll, 4, 4)) /
               (pll_div < 10 ? pll_div + 1 : 8) : 0;
    }
    return G9001_OSC3_HZ / osc3_div[extract32(clock, 8, 3)];
}

static uint64_t g9001_cmu_cycles_ns(uint64_t cycles, uint32_t hz)
{
    return DIV_ROUND_UP(cycles * 1000000000ULL, hz);
}

static bool g9001_cmu_enter_sleep(void *opaque)
{
    G9001State *s = opaque;
    uint16_t options = lduw_le_p(&s->io[G9001_IO_CMU_OPT]);
    unsigned cycles, hz;
    uint64_t switch_ns, stabilize_ns;

    timer_del(s->cmu_timer);
    if (options & G9001_CMU_WAKEUPWT) {
        return false;
    }

    hz = s->cmu_resume_hz = g9001_cmu_selected_hz(s);
    if (!hz) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "g9001-cmu: SLP auto recovery has no source clock\n");
        return true;
    }

    /* The manual specifies several tens of old OSC cycles, without a count. */
    switch_ns = g9001_cmu_cycles_ns(G9001_CMU_SWITCH_CYCLES, s->cmu_active_hz);
    cycles = (options >> 8) * ((options & G9001_CMU_TMHSP) ? 16 : 8192);
    stabilize_ns = g9001_cmu_cycles_ns(cycles, hz);
    timer_mod(s->cmu_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                           switch_ns + stabilize_ns);
    qemu_log_mask(LOG_GUEST_ERROR,
                  "g9001-cmu: SLP auto recovery %u->%u Hz, switch %" PRIu64
                  " ns, stabilize %" PRIu64 " ns\n",
                  s->cmu_active_hz, hz, switch_ns, stabilize_ns);
    return true;
}

static void g9001_cmu_recover_clock(void *opaque)
{
    G9001State *s = opaque;

    if (!s->cpu->env.in_sleep || !s->cpu->cmu_auto_sleep) {
        return;
    }
    s->cmu_active_hz = s->cmu_resume_hz;
    /* A held RTC level can reach the ITC once its clock is running again. */
    if ((s->io[G9001_RTC_INTMODE] & G9001_RTC_INT_ENABLE) && g9001_rtc_held(s)) {
        s->io[G9001_IO_INT_FRTC] |= G9001_IO_INT_RTC_BIT;
        g9001_update_irq(s);
    }
    s1c33_cpu_set_cmu_wake(CPU(s->cpu), true, false);
}

static void g9001_cmu_reset(void *opaque)
{
    G9001State *s = opaque;

    timer_del(s->cmu_timer);
    s->cmu_active_hz = G9001_OSC3_HZ;
    s->io[G9001_IO_CMU_CLKCNTL] = G9001_CMU_SOSC1 | G9001_CMU_SOSC3;
    s->io[G9001_IO_CMU_CLKCNTL + 1] = 0;
    s->io[G9001_IO_CMU_PLL] = 0;
    s->io[G9001_IO_CMU_OPT] = 0;
    s->io[G9001_IO_CMU_OPT + 1] = 0;
}

static void g9001_rtc_schedule(G9001State *s)
{
    static const int64_t period_ns[] = {
        NANOSECONDS_PER_SECOND / 64, NANOSECONDS_PER_SECOND,
        60 * NANOSECONDS_PER_SECOND, 3600 * NANOSECONDS_PER_SECOND,
    };
    uint8_t mode = s->io[G9001_RTC_INTMODE];
    unsigned cycle = mode >> 2;
    bool pulses = (mode & G9001_RTC_INT_ENABLE) &&
                  !(mode & G9001_RTC_INT_LEVEL);
    int64_t now, phase;

    if ((s->io[G9001_RTC_CTRL] & G9001_RTC_COUNTER_STOP) ||
        (!pulses && (s->io[G9001_RTC_INTSTAT] & G9001_RTC_PENDING))) {
        timer_del(s->rtc_timer);
        return;
    }

    g9001_rtc_update(s);
    now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    phase = now - s->rtc_tick_ns;
    /* The minute/hour interrupts use the calendar's carry boundaries. */
    if (cycle >= 2) {
        phase += g9001_rtc_binary(s->io[G9001_RTC_SEC] & 0x7f) *
                 NANOSECONDS_PER_SECOND;
    }
    if (cycle == 3) {
        phase += g9001_rtc_binary(s->io[G9001_RTC_MIN] & 0x7f) *
                 60 * NANOSECONDS_PER_SECOND;
    }
    timer_mod(s->rtc_timer, now + period_ns[cycle] - phase % period_ns[cycle]);
}

static void g9001_rtc_tick(void *opaque)
{
    G9001State *s = opaque;

    uint8_t mode = s->io[G9001_RTC_INTMODE];

    s->io[G9001_RTC_INTSTAT] |= G9001_RTC_PENDING;
    if ((mode & (G9001_RTC_INT_LEVEL | G9001_RTC_INT_ENABLE)) ==
        G9001_RTC_INT_ENABLE) {
        uint32_t hz = g9001_cmu_selected_hz(s) ?: G9001_OSC3_HZ;

        hz >>= extract32(s->io[G9001_IO_CMU_CLKCNTL + 1], 4, 1);
        /*
         * This board exposes a transient RTCIRQ in edge mode. Its exact
         * lifetime is unmeasured, so approximate it with one MCLK cycle.
         * ITC/CMU delivery and the internal pending bit are independent.
         */
        s->rtc_edge_read_until_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                                    g9001_cmu_cycles_ns(1, hz);
    }
    g9001_rtc_update_irq(s, true);
    g9001_rtc_schedule(s);
}

static uint64_t g9001_io_read(void *opaque, hwaddr offset, unsigned size)
{
    G9001State *s = opaque;
    uint64_t value = 0;
    unsigned i;

    if (offset >= G9001_RTC_CTRL && offset <= G9001_RTC_WEEK + 3) {
        g9001_rtc_update(s);
    }

    if (size == 4 && offset >= G9001_MP3_IO && offset < G9001_MP3_IO + 0x60) {
        return g9001_mp3_read(&s->mp3, offset - G9001_MP3_IO);
    }

    for (i = 0; i < size; i++) {
        hwaddr off = offset + i;
        int timer_index = g9001_t16_index(off);
        uint8_t v;

        if (off >= G9001_IO_SIZE) {
            v = 0xff;
        } else if (off >= G9001_IO_PORT_BASE &&
                   off < G9001_IO_PORT_BASE + G9001_KEY_PORTS * 2) {
            hwaddr rel = off - G9001_IO_PORT_BASE;
            unsigned port = rel / 2;

            v = (rel & 1) ? g9001_port_dir(s, port) :
                            g9001_port_pins(s, port);
        } else if (off == G9001_IO_USB_CTL) {
            /* USB_Control: bit7 is polled by the boot code (0x400d60). */
            v = s->io[off];
            if (s->debug_usbctl == 1) {
                v |= 0x80;
            } else if (s->debug_usbctl == 2) {
                v &= 0x7f;
            }
        } else if (off == G9001_IO_SPI_STAT ||
                   off == G9001_IO_SPI_STAT + 1 ||
                   off == G9001_IO_SPI_STAT + 2 ||
                   off == G9001_IO_SPI_STAT + 3) {
            uint32_t st = g9001_spi_stat(s);

            v = (st >> (8 * (off - G9001_IO_SPI_STAT))) & 0xff;
        } else if (off >= G9001_IO_SPI_RXD && off < G9001_IO_SPI_RXD + 4) {
            v = (s->spi.rxd >> (8 * (off - G9001_IO_SPI_RXD))) & 0xff;
        } else if (off >= G9001_IO_ECC0_BASE &&
                   off < G9001_IO_ECC0_BASE + 8) {
            unsigned idx = off - G9001_IO_ECC0_BASE;

            if (!s->ecc.gen) {
                /*
                 * Historic behaviour: echo the parity bytes stored with the
                 * page so the firmware's comparison always succeeds.  It is
                 * what every earlier test ran with, so it stays the default.
                 */
                unsigned area = s->nand.data_size +
                                s->nand.ecc_sector * G9001_NAND_SECTOR_ECC +
                                idx;

                if (s->nand.ignore_ecc) {
                    v = 0xff;
                } else if (s->nand.cached_page >= 0 &&
                           area < s->nand.page_size) {
                    v = s->nand.page[area];
                } else {
                    v = s->nand_ecc[idx];
                }
            } else {
                v = 0xff;
                switch (idx) {
            case 0:             /* pECC0CP  */
                v = s->ecc.cp[0] & 0x3f;
                break;
            case 2:             /* pECC0LPL */
                v = s->ecc.lp[0] & 0xff;
                break;
            case 3:             /* pECC0LPH */
                v = s->ecc.lp[0] >> 8;
                break;
            case 4:             /* pECC1CP  */
                v = s->ecc.cp[1] & 0x3f;
                break;
            case 6:             /* pECC1LPL */
                v = s->ecc.lp[1] & 0xff;
                break;
            case 7:             /* pECC1LPH */
                v = s->ecc.lp[1] >> 8;
                break;
            default:
                break;
                }
            }
        } else if (off == G9001_IO_ECC_RSTRDY) {
            /* both areas ready once a reset has been seen */
            v = 0x03;
        } else if (off == G9001_IO_SDRAMC_INI) {
            /* The init bit and the ready/busy status bits are self-clearing
             * on real silicon; the boot loader polls bits 4 and 3 here. */
            v = s->io[off] | G9001_SDRAMC_INI_READY;
        } else if (off == G9001_RTC_INTSTAT &&
                   !(s->io[G9001_RTC_INTMODE] & G9001_RTC_INT_LEVEL)) {
            v = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) < s->rtc_edge_read_until_ns ?
                G9001_RTC_PENDING : 0;
        } else if (off == G9001_IO_SDRAMC_REF + 3) {
            /* SDRAM accesses are synchronous, so self-refresh starts at once. */
            v = s->io[off] & ~G9001_SDRAMC_REF_SELDO;
            if (s->io[G9001_IO_SDRAMC_REF + 2] & G9001_SDRAMC_REF_SELEN) {
                v |= G9001_SDRAMC_REF_SELDO;
            }
        } else if (timer_index >= 0 &&
                   (off & (G9001_T16_REGS - 2)) == G9001_T16_TC) {
            g9001_t16_advance(s, timer_index);
            g9001_update_irq(s);
            v = extract32(s->t16[timer_index].counter, (off & 1) * 8, 8);
        } else {
            v = s->io[off];
        }
        value |= (uint64_t)v << (8 * i);
        g9001_trace_push(s, off, 1, false, v);
    }

    if (offset == G9001_IO_SPI_RXD && (size == 4 || size == 2)) {
        s->spi.rxd_valid = false;
    }
    if (s->trace_io) {
        info_report("g9001-io rd off=0x%04" HWADDR_PRIx " size=%u val=0x%"
                    PRIx64 " pc=0x%08x", offset, size, value,
                    g9001_current_pc());
    }
    return value;
}

static void g9001_io_write(void *opaque, hwaddr offset, uint64_t value,
                           unsigned size)
{
    G9001State *s = opaque;
    unsigned i;
    bool t16_changed = false;
    bool beep_changed = false;

    if (offset >= G9001_RTC_CTRL && offset <= G9001_RTC_WEEK + 3) {
        g9001_rtc_update(s);
    }

    if (size == 4 && offset >= G9001_MP3_IO && offset < G9001_MP3_IO + 0x60) {
        g9001_mp3_write(s, offset - G9001_MP3_IO, value);
        return;
    }

    if (s->trace_io) {
        info_report("g9001-io wr off=0x%04" HWADDR_PRIx " size=%u val=0x%"
                    PRIx64 " pc=0x%08x", offset, size, value,
                    g9001_current_pc());
    }

    for (i = 0; i < size; i++) {
        hwaddr off = offset + i;
        uint8_t v = (value >> (8 * i)) & 0xff;
        int timer_index = g9001_t16_index(off);

        if (off >= G9001_IO_SIZE) {
            continue;
        }
        g9001_trace_push(s, off, 1, true, v);

        if (off >= G9001_IO_PORT_BASE &&
            off < G9001_IO_PORT_BASE + G9001_KEY_PORTS * 2) {
            s->io[off] = v;
            g9001_key_irq_sample(s, true);
            if ((off - G9001_IO_PORT_BASE) / 2 == G9001_SPI_CS_PORT) {
                g9001_spi_set_cs(s,
                    (g9001_port_dir(s, G9001_SPI_CS_PORT) & G9001_SPI_CS) &&
                    !(g9001_port_data(s, G9001_SPI_CS_PORT) & G9001_SPI_CS));
            }
            continue;
        }

        if (timer_index >= 0) {
            g9001_t16_write(s, timer_index, off, v);
            t16_changed |= timer_index == G9001_T16_0_INDEX;
            beep_changed |= timer_index == G9001_T16_0_INDEX;
            continue;
        }

        switch (off) {
        case G9001_IO_LCDC_PS:
            s->io[off] = v;
            s->lcd_dirty = true;
            break;
        case G9001_IO_LCDC_MADD:
        case G9001_IO_LCDC_MADD + 1:
        case G9001_IO_LCDC_MADD + 2:
        case G9001_IO_LCDC_MADD + 3:
            s->io[off] = v;
            s->lcd_dirty = true;
            break;
        case G9001_IO_LCDC_INT:
            /* write-1-to-clear status bits */
            s->io[off] &= ~v;
            break;
        case G9001_IO_ECC_RSTRDY:
            s->io[off] = 0x03;          /* ECC ready, both areas */
            if (v & 0x01) {
                g9001_ecc_reset(s);
            }
            break;
        case G9001_IO_INT_FK01_FP03:
            if (s->io[G9001_IO_INT_RSTONLY] & BIT(0)) {
                s->io[off] &= ~v;
            } else {
                s->io[off] = v & 0x3f;
            }
            g9001_update_irq(s);
            break;
        case G9001_IO_INT_F16T01:
        case G9001_IO_INT_F16T45:
        case G9001_IO_INT_FLCDC:
            s->io[off] &= ~v;
            g9001_update_irq(s);
            break;
        case G9001_IO_INT_FRTC:
            if (s->io[G9001_IO_INT_RSTONLY] & BIT(0)) {
                s->io[off] &= ~v;
            } else {
                s->io[off] = v & 0x7f;
            }
            g9001_rtc_update_irq(s, false);
            break;
        case G9001_IO_INT_FDMA:
            if (s->io[G9001_IO_INT_RSTONLY] & BIT(0)) {
                s->io[off] &= ~v;
            } else {
                s->io[off] = v & 0x1f;
            }
            g9001_update_irq(s);
            break;
        case G9001_IO_INT_E16T01:
            t16_changed = true;
            s->io[off] = v;
            g9001_update_irq(s);
            break;
        case G9001_IO_INT_E16T45:
        case G9001_IO_INT_EK01_EP03:
        case G9001_IO_INT_PRTC:
        case G9001_IO_INT_PK01L:
        case 0x0263:                  /* pINT_PHD01L */
        case 0x0271:                  /* pINT_EHDMA */
        case 0x0266:                  /* pINT_P16T01 */
        case 0x0268:                  /* pINT_P16T45 */
            s->io[off] = v;
            g9001_update_irq(s);
            break;
        case G9001_IO_INT_ERTC:
        case G9001_IO_CMU_OPT:
            s->io[off] = v;
            g9001_rtc_update_irq(s, false);
            break;
        case G9001_RTC_INTSTAT:
            if (v & G9001_RTC_PENDING) {
                s->io[off] &= ~G9001_RTC_PENDING;
                s->rtc_edge_read_until_ns = 0;
            }
            g9001_rtc_update_irq(s, false);
            break;
        case G9001_RTC_INTMODE:
            v &= 0xf;
            if (v != s->io[off]) {
                s->rtc_edge_read_until_ns = 0;
            }
            s->io[off] = v;
            g9001_rtc_update_irq(s, false);
            break;
        case G9001_RTC_CTRL:
            if (v & G9001_RTC_COUNTER_STOP) {
                s->rtc_edge_read_until_ns = 0;
            }
            s->io[off] = v;
            break;
        case G9001_RTC_INTSTAT + 1 ... G9001_RTC_INTSTAT + 3:
        case G9001_RTC_INTMODE + 1 ... G9001_RTC_INTMODE + 3:
            break;
        case G9001_IO_KEYINTSEL:
            s->io[off] = v & 0x77;
            g9001_key_irq_sample(s, false);
            break;
        case G9001_IO_CMU_GATEDCLK0:
        case G9001_IO_CMU_GATEDCLK1:
            s->io[off] = v;
            break;
        case G9001_IO_CMU_CLKCNTL:
        case G9001_IO_CMU_CLKCNTL + 1:
            g9001_t16_advance(s, G9001_T16_5_INDEX);
            /* fall through */
        case G9001_IO_T16_0CLKCTL:
            g9001_t16_advance(s, G9001_T16_0_INDEX);
            s->io[off] = v;
            g9001_update_irq(s);
            t16_changed = true;
            beep_changed = true;
            break;
        case G9001_IO_T16_5CLKCTL:
            g9001_t16_advance(s, G9001_T16_5_INDEX);
            s->io[off] = v;
            g9001_update_irq(s);
            break;
        case G9001_IO_P1_03_CFP:
            s->io[off] = v;
            beep_changed = true;
            break;
        case G9001_IO_SDRAMC_INI:
            s->io[off] = v;
            break;
        case G9001_IO_SPI_TXD:
        case G9001_IO_SPI_TXD + 1:
        case G9001_IO_SPI_TXD + 2:
        case G9001_IO_SPI_TXD + 3:
            s->io[off] = v;
            if (offset == G9001_IO_SPI_TXD && size == 4 && i == 3) {
                g9001_spi_txd_write(s, ldl_le_p(&s->io[G9001_IO_SPI_TXD]));
            }
            break;
        case G9001_IO_SPI_CTL1:
        case G9001_IO_SPI_CTL1 + 1:
        case G9001_IO_SPI_CTL1 + 2:
        case G9001_IO_SPI_CTL1 + 3:
            s->io[off] = v;
            s->spi.ctl1 = ldl_le_p(&s->io[G9001_IO_SPI_CTL1]);
            break;
        case G9001_IO_SPI_RXD:
        case G9001_IO_SPI_RXD + 1:
        case G9001_IO_SPI_RXD + 2:
        case G9001_IO_SPI_RXD + 3:
            break;
        case G9001_IO_HS2_EN:
            s->io[off] = v & BIT(0);
            if (s->io[off] && (s->io[G9001_IO_HS2_TF] & BIT(0))) {
                g9001_hsdma_run_ch2(s);
            }
            break;
        case 0x112c:                 /* HSDMA0 enable */
        case 0x1c0c:                 /* I2S start */
            s->io[off] = v & BIT(0);
            g9001_pcm_arm(s);
            if (off == 0x1c0c && !(v & 1)) {
                s->io[0x1c14] = 1;
                g9001_pcm_finish(s);
            }
            break;
        case G9001_IO_HS3_EN:
            s->io[off] = v & BIT(0);
            if (s->io[off] && (s->io[G9001_IO_HS3_TF] & BIT(0))) {
                g9001_hsdma_run_ch3(s);
            }
            break;
        case G9001_IO_HS2_TF:
        case G9001_IO_HS3_TF:
            s->io[off] &= ~(v & BIT(0));
            break;
        case G9001_IO_INT_HSD_SWTRIG:
            if ((v & G9001_HS2_BIT) && !(s->io[G9001_IO_INT_HSD23_TRIG] & 0xf)) {
                s->io[G9001_IO_HS2_TF] |= BIT(0);
                if (s->io[G9001_IO_HS2_EN] & BIT(0)) {
                    g9001_hsdma_run_ch2(s);
                }
            }
            if ((v & G9001_HS3_BIT) && !(s->io[G9001_IO_INT_HSD23_TRIG] >> 4)) {
                s->io[G9001_IO_HS3_TF] |= BIT(0);
                if (s->io[G9001_IO_HS3_EN] & BIT(0)) {
                    g9001_hsdma_run_ch3(s);
                }
            }
            break;
        case G9001_IO_ECC_ENA:
            s->io[off] = v;
            s->ecc.enabled = (v & 0x01) != 0;
            break;
        case G9001_IO_ECC_TRIGSEL:
        case G9001_IO_ECC_MD:
            s->io[off] = v;
            break;
        case G9001_IO_CARDSETUP:
            s->io[off] = v;
            if ((v & 0x03) == 0x03 && s->machine != NULL &&
                G9001_MACHINE(s->machine)->nand_kernel_4k &&
                s->nand.page_size != 4224) {
                s->nand.page_size = 4224;
                s->nand.data_size = 4096;
                s->nand.cached_page = -1;
                info_report("g9001-nand: geometry switched to 4 KiB pages "
                            "(#CE11 selected)");
            }
            break;
        default:
            s->io[off] = v;
            break;
        }
    }
    if (t16_changed) {
        g9001_t16_schedule(s);
    }
    if (beep_changed) {
        g9001_beep_update(s);
    }
    if (offset >= G9001_RTC_INTSTAT && offset <= G9001_RTC_WEEK + 3) {
        g9001_rtc_schedule(s);
    }
}

static const MemoryRegionOps g9001_io_ops = {
    .read = g9001_io_read,
    .write = g9001_io_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
        .unaligned = true,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
};

/* ------------------------------------------------------------------------- */
/* keyboard input                                                            */
/* ------------------------------------------------------------------------- */

#define G9001_KEY(row, col) (1 + (row) * G9001_KEY_COLS + (col))

/* Matrix positions from the SR-G9001 panel and the original key table. */
static const uint8_t g9001_keymap[Q_KEY_CODE__MAX] = {
    /* Dictionary modes, favorites, menu and card. */
    [Q_KEY_CODE_F1] = G9001_KEY(0, 1),
    [Q_KEY_CODE_F2] = G9001_KEY(1, 1),
    [Q_KEY_CODE_F3] = G9001_KEY(2, 1),
    [Q_KEY_CODE_F4] = G9001_KEY(3, 1),
    [Q_KEY_CODE_F5] = G9001_KEY(4, 1),
    [Q_KEY_CODE_F6] = G9001_KEY(5, 1),
    [Q_KEY_CODE_F7] = G9001_KEY(6, 1),
    [Q_KEY_CODE_F8] = G9001_KEY(1, 0),
    [Q_KEY_CODE_F9] = G9001_KEY(2, 0),
    [Q_KEY_CODE_F10] = G9001_KEY(7, 1),        /* menu */
    [Q_KEY_CODE_MENU] = G9001_KEY(7, 1),
    [Q_KEY_CODE_F11] = G9001_KEY(6, 0),        /* card */

    /* Second row of panel function keys. */
    [Q_KEY_CODE_F12] = G9001_KEY(5, 0),        /* power */
    [Q_KEY_CODE_TAB] = G9001_KEY(3, 0),        /* multi-dictionary search */
    [Q_KEY_CODE_INSERT] = G9001_KEY(4, 0),     /* example/phrase search */
    [Q_KEY_CODE_BRACKET_LEFT] = G9001_KEY(5, 3),  /* translation display */
    [Q_KEY_CODE_BRACKET_RIGHT] = G9001_KEY(6, 3), /* twin search */
    [Q_KEY_CODE_BACKSLASH] = G9001_KEY(7, 3),  /* display style */
    [Q_KEY_CODE_EQUAL] = G9001_KEY(1, 7),      /* font size */
    [Q_KEY_CODE_HOME] = G9001_KEY(0, 0),       /* history */
    [Q_KEY_CODE_PGUP] = G9001_KEY(2, 7),       /* previous headword */
    [Q_KEY_CODE_PGDN] = G9001_KEY(3, 7),       /* next headword */
    [Q_KEY_CODE_DELETE] = G9001_KEY(6, 6),     /* register/delete */
    [Q_KEY_CODE_BACKSPACE] = G9001_KEY(6, 6),

    [Q_KEY_CODE_Q] = G9001_KEY(0, 2),
    [Q_KEY_CODE_W] = G9001_KEY(1, 2),
    [Q_KEY_CODE_E] = G9001_KEY(2, 2),
    [Q_KEY_CODE_R] = G9001_KEY(3, 2),
    [Q_KEY_CODE_T] = G9001_KEY(4, 2),
    [Q_KEY_CODE_Y] = G9001_KEY(5, 2),
    [Q_KEY_CODE_U] = G9001_KEY(6, 2),
    [Q_KEY_CODE_I] = G9001_KEY(7, 2),
    [Q_KEY_CODE_O] = G9001_KEY(0, 3),
    [Q_KEY_CODE_P] = G9001_KEY(1, 3),
    [Q_KEY_CODE_A] = G9001_KEY(0, 4),
    [Q_KEY_CODE_S] = G9001_KEY(1, 4),
    [Q_KEY_CODE_D] = G9001_KEY(2, 4),
    [Q_KEY_CODE_F] = G9001_KEY(3, 4),
    [Q_KEY_CODE_G] = G9001_KEY(4, 4),
    [Q_KEY_CODE_H] = G9001_KEY(5, 4),
    [Q_KEY_CODE_J] = G9001_KEY(6, 4),
    [Q_KEY_CODE_K] = G9001_KEY(7, 4),
    [Q_KEY_CODE_L] = G9001_KEY(2, 3),
    [Q_KEY_CODE_MINUS] = G9001_KEY(3, 3),
    [Q_KEY_CODE_SEMICOLON] = G9001_KEY(0, 6),  /* spelling */
    [Q_KEY_CODE_Z] = G9001_KEY(0, 5),
    [Q_KEY_CODE_X] = G9001_KEY(1, 5),
    [Q_KEY_CODE_C] = G9001_KEY(2, 5),
    [Q_KEY_CODE_V] = G9001_KEY(3, 5),
    [Q_KEY_CODE_B] = G9001_KEY(4, 5),
    [Q_KEY_CODE_N] = G9001_KEY(5, 5),
    [Q_KEY_CODE_M] = G9001_KEY(6, 5),
    [Q_KEY_CODE_SLASH] = G9001_KEY(4, 3),      /* check / ? * & */

    [Q_KEY_CODE_APOSTROPHE] = G9001_KEY(1, 6), /* phrases */
    [Q_KEY_CODE_COMMA] = G9001_KEY(2, 6),      /* examples/explanation */
    [Q_KEY_CODE_DOT] = G9001_KEY(3, 6),        /* jump */
    [Q_KEY_CODE_ESC] = G9001_KEY(4, 6),
    [Q_KEY_CODE_RET] = G9001_KEY(5, 6),        /* confirm/translate/audio */
    [Q_KEY_CODE_LEFT] = G9001_KEY(4, 7),
    [Q_KEY_CODE_RIGHT] = G9001_KEY(5, 7),
    [Q_KEY_CODE_UP] = G9001_KEY(6, 7),
    [Q_KEY_CODE_DOWN] = G9001_KEY(7, 7),

    /* Alternate legends are interpreted by the firmware, e.g. in calculator. */
    [Q_KEY_CODE_1] = G9001_KEY(0, 2),
    [Q_KEY_CODE_2] = G9001_KEY(1, 2),
    [Q_KEY_CODE_3] = G9001_KEY(2, 2),
    [Q_KEY_CODE_4] = G9001_KEY(3, 2),
    [Q_KEY_CODE_5] = G9001_KEY(4, 2),
    [Q_KEY_CODE_6] = G9001_KEY(5, 2),
    [Q_KEY_CODE_7] = G9001_KEY(6, 2),
    [Q_KEY_CODE_8] = G9001_KEY(7, 2),
    [Q_KEY_CODE_9] = G9001_KEY(0, 3),
    [Q_KEY_CODE_0] = G9001_KEY(1, 3),
    [Q_KEY_CODE_KP_1] = G9001_KEY(0, 2),
    [Q_KEY_CODE_KP_2] = G9001_KEY(1, 2),
    [Q_KEY_CODE_KP_3] = G9001_KEY(2, 2),
    [Q_KEY_CODE_KP_4] = G9001_KEY(3, 2),
    [Q_KEY_CODE_KP_5] = G9001_KEY(4, 2),
    [Q_KEY_CODE_KP_6] = G9001_KEY(5, 2),
    [Q_KEY_CODE_KP_7] = G9001_KEY(6, 2),
    [Q_KEY_CODE_KP_8] = G9001_KEY(7, 2),
    [Q_KEY_CODE_KP_9] = G9001_KEY(0, 3),
    [Q_KEY_CODE_KP_0] = G9001_KEY(1, 3),
    [Q_KEY_CODE_KP_DECIMAL] = G9001_KEY(0, 4), /* A */
    [Q_KEY_CODE_KP_DIVIDE] = G9001_KEY(3, 5),  /* V */
    [Q_KEY_CODE_KP_MULTIPLY] = G9001_KEY(4, 5),/* B */
    [Q_KEY_CODE_KP_SUBTRACT] = G9001_KEY(5, 5),/* N */
    [Q_KEY_CODE_KP_ADD] = G9001_KEY(6, 5),     /* M */
    [Q_KEY_CODE_KP_EQUALS] = G9001_KEY(5, 6),
    [Q_KEY_CODE_KP_ENTER] = G9001_KEY(5, 6),
};

static void g9001_keyboard_event(DeviceState *dev, QemuConsole *src,
                                 InputEvent *evt)
{
    G9001State *s = g9001_active;
    InputKeyEvent *key;
    int qcode;
    unsigned cell, row, col;

    (void)dev;
    (void)src;

    if (s == NULL || evt->type != INPUT_EVENT_KIND_KEY) {
        return;
    }

    key = evt->u.key.data;
    qcode = qemu_input_key_value_to_qcode(key->key);
    if (qcode <= Q_KEY_CODE_UNMAPPED || qcode >= Q_KEY_CODE__MAX) {
        return;
    }
    cell = g9001_keymap[qcode];
    if (!cell || s->host_key_down[qcode] == key->down) {
        return;
    }
    s->host_key_down[qcode] = key->down;
    row = (cell - 1) / G9001_KEY_COLS;
    col = (cell - 1) % G9001_KEY_COLS;

    if (!key->down) {
        if (s->debug_key_col == col && s->debug_key_row == row) {
            return;
        }
        for (unsigned other = 0; other < ARRAY_SIZE(g9001_keymap); other++) {
            if (g9001_keymap[other] == cell && s->host_key_down[other]) {
                return;
            }
        }
    }
    s->key_rows_by_column[col] =
        deposit32(s->key_rows_by_column[col], row, 1, key->down);
    g9001_key_irq_sample(s, true);
}

static const QemuInputHandler g9001_keyboard_handler = {
    .name = "G9001 Keyboard",
    .mask = INPUT_EVENT_MASK_KEY,
    .event = g9001_keyboard_event,
};

/* ------------------------------------------------------------------------- */
/* machine                                                                   */
/* ------------------------------------------------------------------------- */

static void g9001_boot_from_nand(G9001State *s)
{
    G9001Nand *n = &s->nand;
    G9001MachineState *gms;
    uint8_t *rom;
    unsigned config;
    uint16_t checksum = 0;

    if (s->machine == NULL) {
        return;
    }
    gms = G9001_MACHINE(s->machine);

    /* The E08 boot ROM reads page 0 with the small-page geometry. */
    n->small_page = gms->nand_small_page;
    if (!g9001_nand_load_page(s, 0)) {
        error_report("g9001: no NAND image loaded; nothing to boot");
        return;
    }

    rom = n->page;
    config = rom[0];
    info_report("g9001: boot config data %02x %02x %02x %02x "
                "(bus=%u bits, small page=%u B)",
                rom[0], rom[1], rom[2], rom[3],
                (config & 0x30) == 0x20 ? 8 : 16,
                gms->nand_small_page ? G9001_NAND_SMALL_PAGE : 
                                       G9001_NAND_PAGE_DATA);

    /*
     * Manual D.2.3 (figure D.2.3.1): the 512-byte MBR block in the flash is
     * laid out as [4 bytes configuration data][508 bytes executable code],
     * and only the executable code is loaded - from A0RAM 0x0 on.  The config
     * data itself is not copied to A0RAM.
     */
    memcpy(s->a0ram_ptr, rom + 4, G9001_NAND_SMALL_PAGE - 4);

    /*
     * The G9001 power-on handler checks the retained A0RAM boot sector
     * before reusing it. Its last halfword holds the sum of the preceding
     * halfwords, including the padding after the 508-byte NAND payload.
     */
    stw_le_p(s->a0ram_ptr + G9001_NAND_SMALL_PAGE - 4, 0);
    for (unsigned i = 0; i < G9001_NAND_SMALL_PAGE - 2; i += 2) {
        checksum += lduw_le_p(s->a0ram_ptr + i);
    }
    stw_le_p(s->a0ram_ptr + G9001_NAND_SMALL_PAGE - 2, checksum);

    /*
     * The boot ROM leaves a small parameter block at the top of A0RAM; the
     * second stage reads 0x221 (boot mode, compared with 1 at 0x400d48) and
     * 0x3f3 (SDRAM size in MiB, shifted by 20 at 0x400e46).  Seed the values
     * the MBR has been seen to pass on (r2 = 0x20) and let the experiment
     * properties override the mode byte.
     */
    s->a0ram_ptr[0x221] = gms->debug_boot_mode & 0xff;
    if (s->a0ram_ptr[0x3f3] == 0) {
        s->a0ram_ptr[0x3f3] = 0x20;
    }

    /*
     * Register state handed over by the boot ROM: r10/r11 point at the
     * external area 4 base and the internal I/O base (the MBR uses r11 as the
     * peripheral base), and SP has to point into A0RAM because the first
     * thing the MBR does is a call.
     */
    s->cpu->env.regs[10] = G9001_CARD4_BASE;
    s->cpu->env.regs[11] = G9001_IO_BASE;
    /* NAND address cycle counts as detected by the boot ROM (P57 pin). */
    s->cpu->env.regs[15] = gms->nand_small_page ? 1 : 2;   /* column bytes */
    s->cpu->env.regs[14] = 3;                              /* row bytes */
    s->cpu->env.sp = G9001_A0RAM_SIZE;
    s->cpu->env.ttbr = 0x00c00000;

    /*
     * Manual D.2.2 step (2): the boot ROM configures the card interface and
     * the port functions before handing over.  The MBR relies on that, so it
     * only ever toggles the port latches with xbset/xbclr instead of touching
     * the direction registers itself:
     *   P0.2 = CLE, P0.3 = ALE      -> outputs
     *   P5.6 = #CE11                -> output
     *   P3.0/P3.1 = #RE/#WE         -> outputs (bus side, latched 0)
     *   P4.0 = RY/#BY               -> input
     */
    s->io[G9001_IO_PORT_BASE + 0 * 2] = 0x00;       /* P0D  */
    s->io[G9001_IO_PORT_BASE + 0 * 2 + 1] = 0x0c;   /* P0 dir: CLE/ALE */
    s->io[G9001_IO_PORT_BASE + 3 * 2] = 0x00;       /* P3D  */
    s->io[G9001_IO_PORT_BASE + 3 * 2 + 1] = 0x03;   /* P3 dir: #RE/#WE */
    s->io[G9001_IO_PORT_BASE + 4 * 2 + 1] = 0x00;   /* P4 dir: RY/#BY in */
    s->io[G9001_IO_PORT_BASE + 5 * 2] = 0xc0;       /* P5D: #CE11 idle high */
    s->io[G9001_IO_PORT_BASE + 5 * 2 + 1] = 0x40;   /* P5 dir: #CE11 out */

    cpu_set_pc(CPU(s->cpu), 0);
    info_report("g9001: boot ROM hand-off to 0x%08x (r10=0x%08x r11=0x%08x "
                "sp=0x%08x ttbr=0x%08x)", 0, s->cpu->env.regs[10],
                s->cpu->env.regs[11], s->cpu->env.sp, s->cpu->env.ttbr);
}

/*
 * Self-test for the panel path: paint a deterministic 640x480 4bpp pattern in
 * SDRAM, point MADD/MLADD at it and turn the LCDC on, exactly as the firmware
 * would.  The PGM export then has to show the same image back.
 */
static void g9001_lcd_paint_test(G9001State *s)
{
    unsigned x;
    unsigned y;

    if (s->sdram_ptr == NULL) {
        return;
    }
    memset(s->sdram_ptr, 0, G9001_LCD_STRIDE * G9001_LCD_HEIGHT);
    for (y = 0; y < G9001_LCD_HEIGHT; y++) {
        uint8_t *row = s->sdram_ptr + (size_t)y * G9001_LCD_STRIDE;

        for (x = 0; x < G9001_LCD_WIDTH; x++) {
            uint8_t level;

            if (y < 4 || y >= G9001_LCD_HEIGHT - 4 ||
                x < 4 || x >= G9001_LCD_WIDTH - 4) {
                level = 0x0;                    /* black border */
            } else if (x < 240) {
                level = (y / 30) & 0xf;         /* 16 horizontal bands */
            } else if (x < 480) {
                level = ((x / 15) ^ (y / 15)) & 0xf;  /* checkerboard */
            } else {
                level = (x - 480) * 15 / 159;   /* horizontal ramp */
            }
            row[x / 2] |= (x & 1) ? (level << 4) : level;
        }
    }
    stl_le_p(&s->io[G9001_IO_LCDC_HD], 0x0021001a);
    stl_le_p(&s->io[G9001_IO_LCDC_VD], 0x020a01df);
    stl_le_p(&s->io[G9001_IO_LCDC_MADD], G9001_SDRAM_BASE);
    stl_le_p(&s->io[G9001_IO_LCDC_MLADD], G9001_LCD_STRIDE / 4);
    stl_le_p(&s->io[G9001_IO_LCDC_DMD], 0x80000014);
    s->io[G9001_IO_LCDC_PS] = G9001_LCDC_PSAVE_MASK;
    info_report("g9001-lcd: painted 640x480 4bpp test pattern at 0x%08x "
                "(stride %u)", G9001_SDRAM_BASE, G9001_LCD_STRIDE);
}

static void g9001_init(MachineState *machine)
{
    G9001MachineState *gms = G9001_MACHINE(machine);
    G9001State *s = g_new0(G9001State, 1);
    MemoryRegion *sysmem = get_system_memory();
    S1C33CPU *cpu;

    s->machine = machine;
    s->io[G9001_IO_INT_RSTONLY] = 1;
    s->nand.cached_page = -1;
    s->trace_io = gms->trace_io;
    s->poke_fast = gms->debug_poke_fast;
    s->trace_nand = gms->trace_nand;
    s->trace_nand_latch = gms->trace_nand_latch;
    s->trace_nand_latch_log = gms->trace_nand_latch_log;
    s->trace_nand_kernel = gms->trace_nand_kernel;
    s->trace_nand_kernel_pc_min = gms->trace_nand_kernel_pc_min;
    s->mmc.fd = -1;
    if (gms->spi_image_path && gms->spi_image_path[0]) {
        if (g_strcmp0(gms->spi_card_type, "sd") == 0) {
            g9001_sd_open(s, gms->spi_image_path);
        } else {
            g9001_mmc_open(&s->mmc, gms);
        }
    }
    if (gms->debug_exit_on_stall_ms != 0) {
        s->stall_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, g9001_stall_check,
                                      s);
        timer_mod(s->stall_timer,
                  qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) +
                  gms->debug_exit_on_stall_ms);
    }
    if (gms->debug_copy_spec != NULL && gms->debug_copy_spec[0] != '\0') {
        uint32_t ms = gms->debug_copy_ms ? gms->debug_copy_ms : 1000;
        /* copy virtual */ s->copy_timer =
            timer_new_ms(QEMU_CLOCK_VIRTUAL, g9001_copy_cb, s);
        s->copy_period_ms = ms;
        timer_mod(s->copy_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + ms);
    }
    if (gms->debug_io_dump_path != NULL) {
        uint32_t ms = gms->debug_io_dump_ms ? gms->debug_io_dump_ms : 1000;
        QEMUTimer *t = timer_new_ms(QEMU_CLOCK_REALTIME, g9001_io_dump, s);

        timer_mod(t, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + ms);
    }
    if (gms->debug_dump_path != NULL && gms->debug_dump_size != 0) {
        s->dump_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, g9001_mem_dump, s);
        timer_mod(s->dump_timer,
                  qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) +
                  (gms->debug_dump_ms ? gms->debug_dump_ms : 1000));
    }
    if (gms->debug_poke_ms != 0 &&
        ((gms->debug_poke_addr != 0 &&
          (gms->debug_poke_value != 0 || gms->debug_poke_hex != NULL)) ||
         (gms->debug_patches != NULL && gms->debug_patches[0] != '\0'))) {
        s->poke_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, g9001_poke_cb, s);
        timer_mod(s->poke_timer,
                  qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + gms->debug_poke_ms);
        if (gms->debug_patches != NULL && gms->debug_patches[0] != '\0') {
            info_report("g9001: patch list '%s' every 10 ms from %u ms",
                        gms->debug_patches, gms->debug_poke_ms);
        }
        info_report("g9001: poking 0x%08x (%s%s) every 10 ms from %u ms",
                    gms->debug_poke_addr,
                    gms->debug_poke_hex ? gms->debug_poke_hex : "",
                    gms->debug_poke_hex ? "" : "byte",
                    gms->debug_poke_ms);
    }
    if (gms->debug_spi_test) {
        g9001_spi_selftest(s);
    }
    s->debug_gpio_low_port = gms->debug_gpio_low_port;
    s->debug_gpio_low_mask = gms->debug_gpio_low_mask;
    s->debug_key_col = gms->debug_key_col;
    s->debug_key_row = gms->debug_key_row;
    if (gms->debug_key_col < G9001_KEY_COLS &&
        gms->debug_key_row < G9001_KEY_ROWS) {
        s->key_rows_by_column[gms->debug_key_col] = BIT(gms->debug_key_row);
        info_report("g9001: holding key at column %u row %u",
                    gms->debug_key_col, gms->debug_key_row);
    }
    s->trace_irq = gms->trace_irq;
    s->t16_hz = gms->t16_hz;
    s->debug_p1_low_mask = gms->debug_p1_low_mask;
    s->debug_usbctl = gms->debug_usbctl;
    s->debug_boot_mode = gms->debug_boot_mode;
    s->nand_ecc_offset = gms->nand_ecc_offset;
    s->nand.ignore_ecc = gms->nand_ignore_ecc;
    s->ecc.gen = gms->nand_ecc_gen;
    s->nand.spare_real = gms->nand_spare_real;
    s->nand.spare_stream = gms->nand_spare_stream;
    s->nand.spare_per_sector = gms->nand_spare_per_sector;
    s->nand.spare_lba = gms->nand_spare_lba;
    if (gms->nand_bad_blocks != NULL) {
        const char *p = gms->nand_bad_blocks;

        while (*p != 0 && s->nand.bad_count < ARRAY_SIZE(s->nand.bad_blocks)) {
            char *end = NULL;
            unsigned long v = strtoul(p, &end, 0);

            if (end == p) {
                break;
            }
            s->nand.bad_blocks[s->nand.bad_count++] = (uint32_t)v;
            p = end;
            while (*p == ',' || *p == ':' || *p == ' ') {
                p++;
            }
        }
        info_report("g9001: NAND bad blocks skipped by the dump: %u",
                    s->nand.bad_count);
    }

    memory_region_init_ram(&s->a0ram, NULL, "g9001.a0ram",
                           G9001_A0RAM_SIZE, &error_fatal);
    memory_region_add_subregion(sysmem, G9001_A0RAM_BASE, &s->a0ram);
    s->a0ram_ptr = memory_region_get_ram_ptr(&s->a0ram);

    memory_region_init_ram(&s->area1, NULL, "g9001.area1",
                           G9001_AREA1_SIZE, &error_fatal);
    memory_region_add_subregion(sysmem, G9001_AREA1_BASE, &s->area1);
    g9001_mp3_install(s);

    memory_region_init_ram(&s->ivram, NULL, "g9001.ivram",
                           G9001_IVRAM_SIZE, &error_fatal);
    memory_region_add_subregion(sysmem, G9001_IVRAM_BASE, &s->ivram);
    s->ivram_ptr = memory_region_get_ram_ptr(&s->ivram);

    memory_region_init_ram(&s->dstram, NULL, "g9001.dstram",
                           G9001_DSTRAM_SIZE, &error_fatal);
    memory_region_add_subregion(sysmem, G9001_DSTRAM_BASE, &s->dstram);

    memory_region_init_io(&s->io_region, NULL, &g9001_io_ops, s,
                          "g9001.e08-io", G9001_IO_SIZE);
    memory_region_add_subregion(sysmem, G9001_IO_BASE, &s->io_region);

    memory_region_init_io(&s->card4, NULL, &g9001_card_ops_area4, s,
                          "g9001.card-ce4", G9001_CARD4_SIZE);
    memory_region_add_subregion(sysmem, G9001_CARD4_BASE, &s->card4);

    memory_region_init_io(&s->card14, NULL, &g9001_card_ops_area14, s,
                          "g9001.card-area14", G9001_CARD14_SIZE);
    memory_region_add_subregion(sysmem, G9001_CARD14_BASE, &s->card14);

    memory_region_init_io(&s->card11, NULL, &g9001_card_ops_area11, s,
                          "g9001.card-ce11-area11", G9001_CARD11_SIZE);
    memory_region_add_subregion(sysmem, G9001_CARD11_BASE, &s->card11);

    memory_region_add_subregion(sysmem, G9001_SDRAM_BASE, machine->ram);
    s->sdram_ptr = memory_region_get_ram_ptr(machine->ram);

    if (gms->debug_load_spec != NULL && gms->debug_load_spec[0] != '\0') {
        char *spec = g_strdup(gms->debug_load_spec);
        char *colon = strchr(spec, ':');
        uint32_t when = 0;

        if (colon == NULL) {
            error_report("g9001: bad debug-load-file '%s' (want dst:path[:ms])",
                         gms->debug_load_spec);
        } else {
            char *path = colon + 1;
            char *last = strrchr(path, ':');

            /*
             * Optional trailing ":<ms>" so a modified image can be dropped in at a
             * chosen virtual time instead of at reset (avoids the firmware's own
             * clear/table writes racing the injection).
             */
            if (last != NULL && last[1] != '\0' &&
                strspn(last + 1, "0123456789") == strlen(last + 1)) {
                when = (uint32_t)strtoul(last + 1, NULL, 10);
                *last = '\0';
            }
            *colon = '\0';
            if (when == 0) {
                g9001_load_host_file(s, (uint32_t)strtoul(spec, NULL, 0), path);
            } else {
                s->loadfile_addr = (uint32_t)strtoul(spec, NULL, 0);
                s->loadfile_path = g_strdup(path);
                s->loadfile_timer =
                    timer_new_ms(QEMU_CLOCK_VIRTUAL, g9001_loadfile_cb, s);
                timer_mod(s->loadfile_timer,
                          qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + when);
                info_report("g9001: will load '%s' at 0x%x after %u ms",
                            path, s->loadfile_addr, when);
            }
        }
        g_free(spec);
    }

    /*
     * The SDRAMC chip select (#CE7) is decoded into Area 7 (0x400000, 2 MiB)
     * at reset and only later moved to Area 19 (0x10000000) through the SRAMC
     * area-location register; the first stage of the boot loader loads its
     * second stage to 0x400000 and jumps there.  Alias the first 2 MiB of the
     * SDRAM over Area 7 so both views reach the same memory.
     */
    /*
     * Area 7 (0x400000-0x5fffff) holds the boot loader and the kernel.  It
     * must NOT alias the low SDRAM: the firmware OS clears its framebuffer at
     * 0x10000000 by filling it with 0xff, which would wipe the kernel and its
     * trap table if both windows reached the same memory.
     */
    memory_region_init_ram(&s->area7, NULL, "g9001.area7",
                           G9001_AREA7_SIZE, &error_fatal);
    memory_region_add_subregion(sysmem, G9001_AREA7_BASE, &s->area7);
    s->area7_ptr = memory_region_get_ram_ptr(&s->area7);

    g9001_active = s;
    {
        struct tm rtc;
        qemu_get_timedate(&rtc, 0);
        s->io[G9001_RTC_CTRL] = 0x10;
        s->rtc_tick_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        g9001_rtc_store(s, &rtc);
    }
    g9001_nand_reset(s);
    if (!g9001_nand_open(s, gms->nand_image_path)) {
        info_report("g9001: running without a NAND image "
                    "(use -M g9001,nand-image=<dump>)");
    }

    s->con = graphic_console_init(NULL, 0, &g9001_lcd_ops, s);
    qemu_console_resize(s->con, G9001_LCD_WIDTH, G9001_LCD_HEIGHT);

    /*
     * core-variant = E08 keeps the full 32-bit trap-table/jump address (its
     * SDRAM sits above 0x10000000), unlike the L05's 28-bit internal bus.
     * slp-as-nop defaults to on for compatibility. Set it off to model
     * the CMU automatic clock recovery and the RTC interrupt wake paths.
     */
    cpu = S1C33_CPU(s1c33_cpu_create(machine->cpu_type, S1C33_CORE_E08,
                                     gms->slp_as_nop));
    s->cpu = cpu;
    s->cpu->env.sp = G9001_BOOT_STACK_TOP;
    s->cpu->env.ttbr = 0;

    s->kbd_handler = qemu_input_handler_register(NULL,
                                                 &g9001_keyboard_handler);
    qemu_input_handler_activate(s->kbd_handler);

    s->t16_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, g9001_t16_cb, s);
    s->rtc_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, g9001_rtc_tick, s);
    if (!gms->slp_as_nop) {
        s->cmu_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, g9001_cmu_recover_clock, s);
        s->cpu->cmu_sleep_notify = g9001_cmu_enter_sleep;
        s->cpu->cmu_opaque = s;
        g9001_cmu_reset(s);
        qemu_register_reset(g9001_cmu_reset, s);
    }
    s->pcm_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, g9001_pcm_done, s);
    if (gms->audio_player || gms->pcm_output) {
        s->pcm_clip = g_byte_array_new();
    }
    s->io[0x1c14] = 1;
    g9001_t16_schedule(s);
    g9001_rtc_schedule(s);

    g9001_boot_from_nand(s);

    if (gms->debug_lcd_dump_ms != 0) {
        s->lcd_dump_timer = timer_new_ms(QEMU_CLOCK_REALTIME,
                                         g9001_lcd_dump_cb, s);
        timer_mod(s->lcd_dump_timer,
                  qemu_clock_get_ms(QEMU_CLOCK_REALTIME) +
                  gms->debug_lcd_dump_ms);
        info_report("g9001: LCD dump scheduled after %u ms to %s",
                    gms->debug_lcd_dump_ms,
                    gms->debug_lcd_dump_path ?: "g9001-lcd.pgm");
    }
    if (gms->debug_pc_sample_ms != 0) {
        s->pc_sample_timer = timer_new_ms(QEMU_CLOCK_REALTIME,
                                          g9001_pc_sample_cb, s);
        timer_mod(s->pc_sample_timer,
                  qemu_clock_get_ms(QEMU_CLOCK_REALTIME) +
                  gms->debug_pc_sample_ms);
    }
}

static bool g9001_get_trace_io(Object *obj, Error **errp)
{
    return G9001_MACHINE(obj)->trace_io;
}

static void g9001_set_trace_io(Object *obj, bool value, Error **errp)
{
    G9001_MACHINE(obj)->trace_io = value;
}

static bool g9001_get_trace_nand(Object *obj, Error **errp)
{
    return G9001_MACHINE(obj)->trace_nand;
}

static void g9001_set_trace_nand(Object *obj, bool value, Error **errp)
{
    G9001_MACHINE(obj)->trace_nand = value;
}

static bool g9001_get_trace_nand_kernel(Object *obj, Error **errp)
{
    return G9001_MACHINE(obj)->trace_nand_kernel;
}

static void g9001_set_trace_nand_kernel(Object *obj, bool value, Error **errp)
{
    G9001_MACHINE(obj)->trace_nand_kernel = value;
}

static bool g9001_get_trace_nand_latch(Object *obj, Error **errp)
{
    return G9001_MACHINE(obj)->trace_nand_latch;
}

static void g9001_set_trace_nand_latch(Object *obj, bool value, Error **errp)
{
    G9001_MACHINE(obj)->trace_nand_latch = value;
}

static bool g9001_get_trace_nand_latch_log(Object *obj, Error **errp)
{
    return G9001_MACHINE(obj)->trace_nand_latch_log;
}

static void g9001_set_trace_nand_latch_log(Object *obj, bool value,
                                           Error **errp)
{
    G9001_MACHINE(obj)->trace_nand_latch_log = value;
}

static bool g9001_get_trace_irq(Object *obj, Error **errp)
{
    return G9001_MACHINE(obj)->trace_irq;
}

static void g9001_set_trace_irq(Object *obj, bool value, Error **errp)
{
    G9001_MACHINE(obj)->trace_irq = value;
}

static char *g9001_get_audio_player(Object *obj, Error **errp)
{
    return g_strdup(G9001_MACHINE(obj)->audio_player);
}

static void g9001_set_audio_player(Object *obj, const char *value, Error **errp)
{
    G9001MachineState *gms = G9001_MACHINE(obj);

    g_free(gms->audio_player);
    gms->audio_player = g_strdup(value);
}

static char *g9001_get_audio_output(Object *obj, Error **errp)
{
    return g_strdup(G9001_MACHINE(obj)->audio_output);
}

static void g9001_set_audio_output(Object *obj, const char *value, Error **errp)
{
    G9001MachineState *gms = G9001_MACHINE(obj);

    g_free(gms->audio_output);
    gms->audio_output = g_strdup(value);
}

static char *g9001_get_pcm_output(Object *obj, Error **errp)
{
    return g_strdup(G9001_MACHINE(obj)->pcm_output);
}

static void g9001_set_pcm_output(Object *obj, const char *value, Error **errp)
{
    G9001MachineState *gms = G9001_MACHINE(obj);

    g_free(gms->pcm_output);
    gms->pcm_output = g_strdup(value);
}

static char *g9001_get_beep_output(Object *obj, Error **errp)
{
    return g_strdup(G9001_MACHINE(obj)->beep_output);
}

static void g9001_set_beep_output(Object *obj, const char *value, Error **errp)
{
    G9001MachineState *gms = G9001_MACHINE(obj);

    g_free(gms->beep_output);
    gms->beep_output = g_strdup(value);
}

static char *g9001_get_nand_image(Object *obj, Error **errp)
{
    return g_strdup(G9001_MACHINE(obj)->nand_image_path);
}

static void g9001_set_nand_image(Object *obj, const char *value, Error **errp)
{
    G9001MachineState *gms = G9001_MACHINE(obj);

    g_free(gms->nand_image_path);
    gms->nand_image_path = g_strdup(value);
}

static char *g9001_get_lcd_dump_path(Object *obj, Error **errp)
{
    return g_strdup(G9001_MACHINE(obj)->debug_lcd_dump_path);
}

static void g9001_set_lcd_dump_path(Object *obj, const char *value,
                                    Error **errp)
{
    G9001MachineState *gms = G9001_MACHINE(obj);

    g_free(gms->debug_lcd_dump_path);
    gms->debug_lcd_dump_path = g_strdup(value);
}

static bool g9001_get_nand_save(Object *obj, Error **errp)
{
    return G9001_MACHINE(obj)->nand_save;
}

static void g9001_set_nand_save(Object *obj, bool value, Error **errp)
{
    G9001_MACHINE(obj)->nand_save = value;
}

static char *g9001_get_dump_path(Object *obj, Error **errp)
{
    return g_strdup(G9001_MACHINE(obj)->debug_dump_path);
}

static void g9001_set_dump_path(Object *obj, const char *value, Error **errp)
{
    G9001MachineState *gms = G9001_MACHINE(obj);

    g_free(gms->debug_dump_path);
    gms->debug_dump_path = g_strdup(value);
}

static char *g9001_get_poke_hex(Object *obj, Error **errp)
{
    return g_strdup(G9001_MACHINE(obj)->debug_poke_hex);
}

static void g9001_set_poke_hex(Object *obj, const char *value, Error **errp)
{
    G9001MachineState *gms = G9001_MACHINE(obj);

    g_free(gms->debug_poke_hex);
    gms->debug_poke_hex = g_strdup(value);
}

static bool g9001_get_poke_fast(Object *obj, Error **errp)
{
    return G9001_MACHINE(obj)->debug_poke_fast;
}

static void g9001_set_poke_fast(Object *obj, bool value, Error **errp)
{
    G9001_MACHINE(obj)->debug_poke_fast = value;
}

static char *g9001_get_copy_spec(Object *obj, Error **errp)
{
    return g_strdup(G9001_MACHINE(obj)->debug_copy_spec);
}

static void g9001_set_copy_spec(Object *obj, const char *value, Error **errp)
{
    G9001MachineState *gms = G9001_MACHINE(obj);

    g_free(gms->debug_copy_spec);
    gms->debug_copy_spec = g_strdup(value);
}

static char *g9001_get_copy_until(Object *obj, Error **errp)
{
    G9001MachineState *gms = G9001_MACHINE(obj);
    char buf[64];

    snprintf(buf, sizeof(buf), "0x%x:0x%x", gms->debug_copy_until_addr,
             gms->debug_copy_until_val);
    return g_strdup(buf);
}

static void g9001_set_copy_until(Object *obj, const char *value, Error **errp)
{
    G9001MachineState *gms = G9001_MACHINE(obj);
    char *end = NULL;
    unsigned long a;

    if (value == NULL || value[0] == '\0') {
        gms->debug_copy_until_set = false;
        return;
    }
    a = strtoul(value, &end, 0);
    if (end == value || *end != ':') {
        error_report("g9001: bad debug-copy-until '%s' (want addr:value)", value);
        gms->debug_copy_until_set = false;
        return;
    }
    gms->debug_copy_until_addr = (uint32_t)a;
    gms->debug_copy_until_val = (uint32_t)strtoul(end + 1, NULL, 0);
    gms->debug_copy_until_set = true;
}

static bool g9001_get_copy_once(Object *obj, Error **errp){
    return G9001_MACHINE(obj)->debug_copy_once;
}

static void g9001_set_copy_once(Object *obj, bool value, Error **errp)
{
    G9001_MACHINE(obj)->debug_copy_once = value;
}

static char *g9001_get_load_spec(Object *obj, Error **errp){
    return g_strdup(G9001_MACHINE(obj)->debug_load_spec);
}

static void g9001_set_load_spec(Object *obj, const char *value, Error **errp)
{
    G9001MachineState *gms = G9001_MACHINE(obj);

    g_free(gms->debug_load_spec);
    gms->debug_load_spec = g_strdup(value);
}

static char *g9001_get_patches(Object *obj, Error **errp)
{
    return g_strdup(G9001_MACHINE(obj)->debug_patches);
}

static void g9001_set_patches(Object *obj, const char *value, Error **errp)
{
    G9001MachineState *gms = G9001_MACHINE(obj);

    g_free(gms->debug_patches);
    gms->debug_patches = g_strdup(value);
}

static char *g9001_get_io_dump_path(Object *obj, Error **errp)
{
    return g_strdup(G9001_MACHINE(obj)->debug_io_dump_path);
}

static void g9001_set_io_dump_path(Object *obj, const char *value, Error **errp)
{
    G9001MachineState *gms = G9001_MACHINE(obj);

    g_free(gms->debug_io_dump_path);
    gms->debug_io_dump_path = g_strdup(value);
}

static char *g9001_get_spi_image(Object *obj, Error **errp)
{
    return g_strdup(G9001_MACHINE(obj)->spi_image_path);
}

static void g9001_set_spi_image(Object *obj, const char *value, Error **errp)
{
    G9001MachineState *gms = G9001_MACHINE(obj);

    g_free(gms->spi_image_path);
    gms->spi_image_path = g_strdup(value);
}

static char *g9001_get_spi_card_type(Object *obj, Error **errp)
{
    return g_strdup(G9001_MACHINE(obj)->spi_card_type ?: "mmc");
}

static void g9001_set_spi_card_type(Object *obj, const char *value, Error **errp)
{
    G9001MachineState *gms = G9001_MACHINE(obj);

    if (strcmp(value, "mmc") && strcmp(value, "sd") && strcmp(value, "dict")) {
        error_setg(errp, "spi-card-type must be 'mmc', 'sd' or 'dict'");
        return;
    }
    g_free(gms->spi_card_type);
    gms->spi_card_type = g_strdup(value);
}

static bool g9001_get_trace_spi(Object *obj, Error **errp)
{
    return G9001_MACHINE(obj)->trace_spi;
}

static void g9001_set_trace_spi(Object *obj, bool value, Error **errp)
{
    G9001_MACHINE(obj)->trace_spi = value;
}

static char *g9001_get_mmc_cid(Object *obj, Error **errp)
{
    return g_strdup(G9001_MACHINE(obj)->mmc_cid_hex);
}

static void g9001_set_mmc_cid(Object *obj, const char *value, Error **errp)
{
    G9001MachineState *gms = G9001_MACHINE(obj);

    g_free(gms->mmc_cid_hex);
    gms->mmc_cid_hex = g_strdup(value);
}

static char *g9001_get_mmc_csd(Object *obj, Error **errp)
{
    return g_strdup(G9001_MACHINE(obj)->mmc_csd_hex);
}

static void g9001_set_mmc_csd(Object *obj, const char *value, Error **errp)
{
    G9001MachineState *gms = G9001_MACHINE(obj);

    g_free(gms->mmc_csd_hex);
    gms->mmc_csd_hex = g_strdup(value);
}

static bool g9001_get_spi_test(Object *obj, Error **errp)
{
    return G9001_MACHINE(obj)->debug_spi_test;
}

static void g9001_set_spi_test(Object *obj, bool value, Error **errp)
{
    G9001_MACHINE(obj)->debug_spi_test = value;
}

static bool g9001_get_nand_ignore_ecc(Object *obj, Error **errp)
{
    return G9001_MACHINE(obj)->nand_ignore_ecc;
}

static void g9001_set_nand_ignore_ecc(Object *obj, bool value, Error **errp)
{
    G9001_MACHINE(obj)->nand_ignore_ecc = value;
}

static bool g9001_get_nand_ecc_gen(Object *obj, Error **errp)
{
    return G9001_MACHINE(obj)->nand_ecc_gen;
}

static void g9001_set_nand_ecc_gen(Object *obj, bool value, Error **errp)
{
    G9001_MACHINE(obj)->nand_ecc_gen = value;
}

static bool g9001_get_nand_spare_lba(Object *obj, Error **errp)
{
    return G9001_MACHINE(obj)->nand_spare_lba;
}

static void g9001_set_nand_spare_lba(Object *obj, bool value, Error **errp)
{
    G9001_MACHINE(obj)->nand_spare_lba = value;
}

static bool g9001_get_nand_spare_real(Object *obj, Error **errp)
{
    return G9001_MACHINE(obj)->nand_spare_real;
}

static void g9001_set_nand_spare_real(Object *obj, bool value, Error **errp)
{
    G9001_MACHINE(obj)->nand_spare_real = value;
}

static bool g9001_get_nand_spare_stream(Object *obj, Error **errp)
{
    return G9001_MACHINE(obj)->nand_spare_stream;
}

static void g9001_set_nand_spare_stream(Object *obj, bool value, Error **errp)
{
    G9001_MACHINE(obj)->nand_spare_stream = value;
}

static bool g9001_get_nand_spare_per_sector(Object *obj, Error **errp)
{
    return G9001_MACHINE(obj)->nand_spare_per_sector;
}

static void g9001_set_nand_spare_per_sector(Object *obj, bool value,
                                            Error **errp)
{
    G9001_MACHINE(obj)->nand_spare_per_sector = value;
}

static char *g9001_get_nand_bad_blocks(Object *obj, Error **errp)
{
    return g_strdup(G9001_MACHINE(obj)->nand_bad_blocks);
}

static void g9001_set_nand_bad_blocks(Object *obj, const char *value,
                                      Error **errp)
{
    G9001MachineState *gms = G9001_MACHINE(obj);

    g_free(gms->nand_bad_blocks);
    gms->nand_bad_blocks = g_strdup(value);
}

static bool g9001_get_slp_as_nop(Object *obj, Error **errp)
{
    return G9001_MACHINE(obj)->slp_as_nop;
}

static void g9001_set_slp_as_nop(Object *obj, bool value, Error **errp)
{
    G9001_MACHINE(obj)->slp_as_nop = value;
}

static bool g9001_get_kernel_4k(Object *obj, Error **errp)
{
    return G9001_MACHINE(obj)->nand_kernel_4k;
}

static void g9001_set_kernel_4k(Object *obj, bool value, Error **errp)
{
    G9001_MACHINE(obj)->nand_kernel_4k = value;
}

static bool g9001_get_force_event(Object *obj, Error **errp)
{
    return G9001_MACHINE(obj)->debug_force_event;
}

static void g9001_set_force_event(Object *obj, bool value, Error **errp)
{
    G9001_MACHINE(obj)->debug_force_event = value;
}

static bool g9001_get_lcd_test(Object *obj, Error **errp)
{
    return G9001_MACHINE(obj)->debug_lcd_test;
}

static void g9001_set_lcd_test(Object *obj, bool value, Error **errp)
{
    G9001_MACHINE(obj)->debug_lcd_test = value;
}

static void g9001_machine_instance_init(Object *obj)
{
    G9001MachineState *gms = G9001_MACHINE(obj);
    gms->debug_lcd_dump_path = g_strdup("g9001-lcd.pgm");
    gms->nand_id = G9001_NAND_DEFAULT_ID;
    gms->nand_small_page = true;
    gms->nand_save = false;
    gms->nand_cle_pin = 2;          /* P0.2 = CLE  */
    gms->nand_ale_pin = 3;          /* P0.3 = ALE  */
    gms->nand_ryby_pin = 4 * 8 + 0; /* P4.0 = RY/#BY */
    gms->debug_gpio_low_port = 0xffffffff;
    gms->nand_ignore_ecc = true;
    gms->slp_as_nop = true;
    gms->debug_dump_addr = 0x10000000;
    gms->debug_dump_ms = 1000;
    gms->debug_gpio_low_mask = 0;
    gms->debug_key_col = 0xffffffff;
    gms->debug_key_row = 0xffffffff;
    gms->nand_ecc_offset = G9001_NAND_RAW_PAGE - 8;

    object_property_add_str(obj, "audio-player",
                            g9001_get_audio_player, g9001_set_audio_player);
    object_property_set_description(obj, "audio-player",
                                    "Play dictionary MP3 and buzzer WAV via an ffplay-compatible executable");
    object_property_add_str(obj, "audio-output",
                            g9001_get_audio_output, g9001_set_audio_output);
    object_property_set_description(obj, "audio-output",
                                    "Write the last dictionary pronunciation to this MP3 file");
    object_property_add_str(obj, "pcm-output",
                            g9001_get_pcm_output, g9001_set_pcm_output);
    object_property_set_description(obj, "pcm-output",
                                    "Write the last HSDMA0 I2S playback to this WAV file");
    object_property_add_str(obj, "beep-output",
                            g9001_get_beep_output, g9001_set_beep_output);
    object_property_set_description(obj, "beep-output",
                                    "Write the last buzzer tone to this WAV file");
    object_property_add_str(obj, "nand-image",
                            g9001_get_nand_image, g9001_set_nand_image);
    object_property_set_description(obj, "nand-image",
                                    "Raw NAND dump (2048+64 byte pages, "
                                    "64 pages/block) to boot from");
    object_property_add_uint32_ptr(obj, "nand-id", &gms->nand_id,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "nand-id",
                                    "First four NAND ID bytes, most significant "
                                    "byte first (default 0x20d35195, followed "
                                    "by 0x58 for NAND08GW3B2C)");
    object_property_add_bool(obj, "nand-save", g9001_get_nand_save,
                             g9001_set_nand_save);
    object_property_set_description(obj, "nand-save",
                                    "Write back programmed/erased NAND pages "
                                    "to the image file (default off)");
    object_property_add_str(obj, "debug-lcd-dump-path",
                            g9001_get_lcd_dump_path, g9001_set_lcd_dump_path);
    object_property_set_description(obj, "debug-lcd-dump-path",
                                    "Path for debug-lcd-dump-ms output PGM");
    object_property_add_uint32_ptr(obj, "debug-lcd-dump-ms",
                                   &gms->debug_lcd_dump_ms,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "debug-lcd-dump-ms",
                                    "Dump the LCD framebuffer as PGM after "
                                    "this many host milliseconds");
    object_property_add_uint32_ptr(obj, "debug-pc-sample-ms",
                                   &gms->debug_pc_sample_ms,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "debug-pc-sample-ms",
                                    "Log the guest PC/SP and LCD state every "
                                    "this many host milliseconds");
    object_property_add_bool(obj, "trace-io", g9001_get_trace_io,
                             g9001_set_trace_io);
    object_property_set_description(obj, "trace-io",
                                    "Log every E08 I/O and card window access");
    object_property_add_bool(obj, "trace-nand", g9001_get_trace_nand,
                             g9001_set_trace_nand);
    object_property_set_description(obj, "trace-nand",
                                    "Log NAND command/address/data activity");
    object_property_add_bool(obj, "trace-nand-latch-log",
                             g9001_get_trace_nand_latch_log,
                             g9001_set_trace_nand_latch_log);
    object_property_set_description(obj, "trace-nand-latch-log",
                                    "Latch trace through qemu_log so it lands in "
                                    "the same -D file as -d trace-calls");
    object_property_add_bool(obj, "trace-nand-latch",
                             g9001_get_trace_nand_latch,
                             g9001_set_trace_nand_latch);
    object_property_set_description(obj, "trace-nand-latch",
                                    "Log only the latched (col,row) of every "
                                    "NAND command, without the per-byte noise");
    object_property_add_bool(obj, "trace-nand-kernel",
                             g9001_get_trace_nand_kernel,
                             g9001_set_trace_nand_kernel);
    object_property_set_description(obj, "trace-nand-kernel",
                                    "Log only the kernel NAND accesses "
                                    "(Area 11/14 windows, not the MBR)");
    object_property_add_uint32_ptr(obj, "trace-nand-kernel-pc-min",
                                   &gms->trace_nand_kernel_pc_min,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "trace-nand-kernel-pc-min",
                                    "Only log kernel NAND accesses made from a "
                                    "pc >= this address (0 = no filter); also "
                                    "raises the per-window byte cap");
    object_property_add_bool(obj, "trace-irq", g9001_get_trace_irq,
                             g9001_set_trace_irq);
    object_property_set_description(obj, "trace-irq",
                                    "Log every interrupt raised to the CPU");
    object_property_add_uint32_ptr(obj, "t16-hz", &gms->t16_hz,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "t16-hz",
                                    "Override the input clock in Hz for "
                                    "16-bit timers 0, 4 and 5");
    object_property_add_uint32_ptr(obj, "debug-p1-low-mask",
                                   &gms->debug_p1_low_mask,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "debug-p1-low-mask",
                                    "Force selected P1 input bits low "
                                    "(e.g. 4 = P1.2, a boot-time GPIO test)");
    object_property_add_uint32_ptr(obj, "debug-usbctl", &gms->debug_usbctl,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "debug-usbctl",
                                    "Override USB_Control (0x300921) bit7: "
                                    "0 = as written, 1 = set, 2 = clear");
    object_property_add_uint32_ptr(obj, "debug-boot-mode",
                                   &gms->debug_boot_mode,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "debug-boot-mode",
                                    "Byte left at A0RAM 0x221 for the second "
                                    "stage (0x400d48 compares it with 1)");
    object_property_add_uint32_ptr(obj, "debug-exit-on-stall-ms",
                                   &gms->debug_exit_on_stall_ms,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "debug-exit-on-stall-ms",
                                    "Shut down once the guest stops issuing "
                                    "NAND work for a few intervals");
    object_property_add_uint32_ptr(obj, "debug-dump-mem-addr",
                                   &gms->debug_dump_addr,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "debug-dump-mem-addr",
                                    "Guest physical address for a memory dump");
    object_property_add_uint32_ptr(obj, "debug-dump-mem-size",
                                   &gms->debug_dump_size,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "debug-dump-mem-size",
                                    "Bytes to dump (0 disables the dump)");
    object_property_add_uint32_ptr(obj, "debug-dump-mem-ms",
                                   &gms->debug_dump_ms,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "debug-dump-mem-ms",
                                    "Dump the memory after this many ms");
    object_property_add_uint32_ptr(obj, "debug-poke-addr",
                                   &gms->debug_poke_addr,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "debug-poke-addr",
                                    "Guest byte address poked with debug-poke-value");
    object_property_add_uint32_ptr(obj, "debug-poke-value",
                                   &gms->debug_poke_value,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "debug-poke-value",
                                    "Byte written to debug-poke-addr every 10 ms");
    object_property_add_uint32_ptr(obj, "debug-poke-ms",
                                   &gms->debug_poke_ms,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "debug-poke-ms",
                                    "Start the poke after this many ms");
    object_property_add_bool(obj, "debug-poke-fast",
                             g9001_get_poke_fast, g9001_set_poke_fast);
    object_property_set_description(obj, "debug-poke-fast",
                                    "Re-apply debug-patches every 0.2 ms");
    object_property_add_str(obj, "debug-copy",
                            g9001_get_copy_spec, g9001_set_copy_spec);
    object_property_set_description(obj, "debug-copy",
                                    "One-shot guest RAM copy 'dst:src:len'");
    object_property_add_uint32_ptr(obj, "debug-copy-ms",
                                   &gms->debug_copy_ms,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "debug-copy-ms",
                                    "When to run debug-copy (ms, realtime)");
    object_property_add_bool(obj, "debug-copy-once", g9001_get_copy_once,
                             g9001_set_copy_once);
    object_property_set_description(obj, "debug-copy-once",
                                    "Fire debug-copy once at debug-copy-ms "
                                    "instead of repeating");
    object_property_add_uint32_ptr(obj, "debug-copy-gate",
                                   &gms->debug_copy_gate,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "debug-copy-gate",
                                    "Wait until this guest word is nonzero "
                                    "before doing the (one-shot) debug-copy");
    object_property_add_str(obj, "debug-copy-until",
                            g9001_get_copy_until, g9001_set_copy_until);
    object_property_set_description(obj, "debug-copy-until",
                                    "Keep copying while memory[addr]==value "
                                    "('addr:value'); stop as soon as it changes, "
                                    "so a copy never races the firmware's own "
                                    "relocation");
    object_property_add_str(obj, "debug-load-file",
                            g9001_get_load_spec, g9001_set_load_spec);
    object_property_set_description(obj, "debug-load-file",
                                    "Load a host file into guest RAM at reset "
                                    "'dst:path', e.g. 0x100D8C00:/tmp/x.dll");
    object_property_add_str(obj, "debug-patches",
                            g9001_get_patches, g9001_set_patches);
    object_property_set_description(obj, "debug-patches",
                                    "addr:hex;addr:hex list applied every 10 ms "
                                    "(debug-poke-ms), e.g. "
                                    "0x11E9EA24:0000;0x11FFC010:14");
    object_property_add_str(obj, "debug-poke-hex",
                            g9001_get_poke_hex, g9001_set_poke_hex);
    object_property_set_description(obj, "debug-poke-hex",
                                    "Hex byte string (e.g. 6c0a0640) poked at "
                                    "debug-poke-addr; overrides debug-poke-value");
    object_property_add_str(obj, "debug-dump-io-path",
                            g9001_get_io_dump_path, g9001_set_io_dump_path);
    object_property_set_description(obj, "debug-dump-io-path",
                                    "File that receives the internal IO image");
    object_property_add_uint32_ptr(obj, "debug-dump-io-ms",
                                   &gms->debug_io_dump_ms,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "debug-dump-io-ms",
                                    "When to write the IO image (ms, realtime)");
    object_property_add_str(obj, "debug-dump-mem-path",
                            g9001_get_dump_path, g9001_set_dump_path);
    object_property_set_description(obj, "debug-dump-mem-path",
                                    "File that receives the memory dump");
    object_property_add_str(obj, "spi-image",
                            g9001_get_spi_image, g9001_set_spi_image);
    object_property_set_description(obj, "spi-image",
                                    "Raw SD/MMC card image served in SPI mode");
    object_property_add_str(obj, "spi-card-type",
                            g9001_get_spi_card_type, g9001_set_spi_card_type);
    object_property_set_description(obj, "spi-card-type",
                                    "mmc (read-only, default), dict (EDICT MMC), "
                                    "or sd (writable)");
    object_property_add_str(obj, "mmc-cid-hex",
                            g9001_get_mmc_cid, g9001_set_mmc_cid);
    object_property_set_description(obj, "mmc-cid-hex",
                                    "32 hex digits: card CID (identity)");
    object_property_add_str(obj, "mmc-csd-hex",
                            g9001_get_mmc_csd, g9001_set_mmc_csd);
    object_property_set_description(obj, "mmc-csd-hex",
                                    "32 hex digits: card CSD (capacity/flags)");
    object_property_add_uint32_ptr(obj, "mmc-capacity-mb",
                                   &gms->mmc_capacity_mb,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "mmc-capacity-mb",
                                    "Override synthesized MMC capacity in MiB");
    object_property_add_bool(obj, "debug-spi-test",
                             g9001_get_spi_test, g9001_set_spi_test);
    object_property_set_description(obj, "debug-spi-test",
                                    "Run a scripted MMC exchange "
                                    "through the SPI model and log it");
    object_property_add_bool(obj, "trace-spi",
                             g9001_get_trace_spi, g9001_set_trace_spi);
    object_property_set_description(obj, "trace-spi", "Log SPI MMC commands");
    object_property_add_uint32_ptr(obj, "debug-gpio-low-port",
                                   &gms->debug_gpio_low_port,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "debug-gpio-low-port",
                                    "P<n> whose input pins are forced low");
    object_property_add_uint32_ptr(obj, "debug-gpio-low-mask",
                                   &gms->debug_gpio_low_mask,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "debug-gpio-low-mask",
                                    "Bit mask of pins forced low on that port");
    object_property_add_uint32_ptr(obj, "debug-key-col",
                                   &gms->debug_key_col,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "debug-key-col",
                                    "Hold a key down: matrix column (0..7)");
    object_property_add_uint32_ptr(obj, "debug-key-row",
                                   &gms->debug_key_row,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "debug-key-row",
                                    "Hold a key down: matrix row (0..7)");
    object_property_add_bool(obj, "nand-ignore-ecc",
                             g9001_get_nand_ignore_ecc,
                             g9001_set_nand_ignore_ecc);
    object_property_set_description(obj, "nand-ignore-ecc",
                                    "Return a blank (all-FF) spare area so the "
                                    "firmware software ECC check accepts every "
                                    "page");
    object_property_add_bool(obj, "nand-ecc-gen",
                             g9001_get_nand_ecc_gen,
                             g9001_set_nand_ecc_gen);
    object_property_set_description(obj, "nand-ecc-gen",
                                    "Expose the ECC computed by the E08 "
                                    "generator (manual V.4.6) in pECC0CP.. "
                                    "pECC1LPH instead of echoing the stored "
                                    "parity bytes");
    object_property_add_bool(obj, "nand-spare-lba",
                             g9001_get_nand_spare_lba,
                             g9001_set_nand_spare_lba);
    object_property_set_description(obj, "nand-spare-lba",
                                    "With nand-ignore-ecc, keep the eight "
                                    "block bookkeeping bytes of each 16-byte "
                                    "spare group real and blank only the ECC");
    object_property_add_bool(obj, "nand-spare-real",
                             g9001_get_nand_spare_real,
                             g9001_set_nand_spare_real);
    object_property_set_description(obj, "nand-spare-real",
                                    "Keep nand-ignore-ecc for the interleaved "
                                    "ECC bytes but return the stored spare "
                                    "bytes when the firmware reads the spare "
                                    "area directly (column >= page data size)");
    object_property_add_bool(obj, "nand-spare-stream",
                             g9001_get_nand_spare_stream,
                             g9001_set_nand_spare_stream);
    object_property_set_description(obj, "nand-spare-stream",
                                    "Treat every column, including >= page data "
                                    "size, as a position in the interleaved "
                                    "512+8 stream instead of the raw spare area");
    object_property_add_bool(obj, "nand-spare-per-sector",
                             g9001_get_nand_spare_per_sector,
                             g9001_set_nand_spare_per_sector);
    object_property_set_description(obj, "nand-spare-per-sector",
                                    "Spare area is 16 bytes per 512-byte sector "
                                    "(8 bytes of block bookkeeping then 8 ECC "
                                    "bytes) instead of a packed ECC area");
    object_property_add_str(obj, "nand-bad-blocks",
                            g9001_get_nand_bad_blocks,
                            g9001_set_nand_bad_blocks);
    object_property_set_description(obj, "nand-bad-blocks",
                                    "Comma separated *device* block numbers "
                                    "that the NAND dump skipped (bad blocks). "
                                    "The model subtracts them so the firmware's "
                                    "physical block numbers land on the right "
                                    "dump blocks");
    object_property_add_bool(obj, "nand-kernel-4k",
                             g9001_get_kernel_4k, g9001_set_kernel_4k);
    object_property_set_description(obj, "nand-kernel-4k",
                                    "Switch the NAND geometry to 4 KiB pages "
                                    "when the kernel programs pCARDSETUP");
    object_property_add_bool(obj, "slp-as-nop",
                             g9001_get_slp_as_nop, g9001_set_slp_as_nop);
    object_property_set_description(obj, "slp-as-nop",
                                    "Treat SLP as a NOP (default on): the "
                                    "firmware uses it as a clock-settling "
                                    "delay with PSR.IE clear, so nothing could "
                                    "wake the CPU in the model");
    object_property_add_bool(obj, "debug-force-event",
                             g9001_get_force_event,
                             g9001_set_force_event);
    object_property_set_description(obj, "debug-force-event",
                                    "Diagnostic: set [0x4040FC]=1 while the "
                                    "loader spins on its idle HALT");
    object_property_add_bool(obj, "debug-lcd-test",
                             g9001_get_lcd_test, g9001_set_lcd_test);
    object_property_set_description(obj, "debug-lcd-test",
                                    "Paint a 640x480 4bpp test pattern into "
                                    "SDRAM, point the LCDC at it and enable "
                                    "the panel (verifies the renderer)");
    object_property_add_uint32_ptr(obj, "nand-cle-pin", &gms->nand_cle_pin,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "nand-cle-pin",
                                    "GPIO pin driving NAND CLE as port*8+bit "
                                    "(-1 = not wired)");
    object_property_add_uint32_ptr(obj, "nand-ale-pin", &gms->nand_ale_pin,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "nand-ale-pin",
                                    "GPIO pin driving NAND ALE as port*8+bit "
                                    "(-1 = not wired)");
    object_property_add_uint32_ptr(obj, "nand-ryby-pin", &gms->nand_ryby_pin,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "nand-ryby-pin",
                                    "GPIO pin reading NAND RY/#BY as "
                                    "port*8+bit (default 32 = P4.0)");
    object_property_add_uint32_ptr(obj, "nand-ecc-offset",
                                   &gms->nand_ecc_offset,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "nand-ecc-offset",
                                    "Offset inside the raw page whose last 8 "
                                    "bytes are echoed into the ECC registers "
                                    "(default 4216)");
}

static void g9001_machine_instance_finalize(Object *obj)
{
    G9001MachineState *gms = G9001_MACHINE(obj);

    g_free(gms->audio_player);
    g_free(gms->audio_output);
    g_free(gms->beep_output);
    g_free(gms->pcm_output);
    g_free(gms->nand_image_path);
    g_free(gms->nand_bad_blocks);
    g_free(gms->debug_lcd_dump_path);
    g_free(gms->debug_load_spec);
    g_free(gms->spi_image_path);
    g_free(gms->spi_card_type);
    g_free(gms->mmc_cid_hex);
    g_free(gms->mmc_csd_hex);
    if (g9001_active != NULL) {
        g9001_nand_close(g9001_active);
        g_clear_pointer(&g9001_active->mp3.clip, g_byte_array_unref);
        timer_free(g9001_active->pcm_timer);
        timer_free(g9001_active->rtc_timer);
        if (g9001_active->cmu_timer) {
            qemu_unregister_reset(g9001_cmu_reset, g9001_active);
            timer_free(g9001_active->cmu_timer);
        }
        g_clear_pointer(&g9001_active->pcm_clip, g_byte_array_unref);
        if (g9001_active->mmc.fd >= 0) {
            close(g9001_active->mmc.fd);
        }
        g9001_active = NULL;
    }
}

static void g9001_machine_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "SII G9001 (Epson S1C33E08, 640x480 mono TFT, research)";
    mc->init = g9001_init;
    mc->default_cpu_type = TYPE_C33L05_CPU;
    mc->default_ram_size = G9001_DEFAULT_RAM;
    mc->default_ram_id = "g9001.sdram";
    mc->max_cpus = 1;
    mc->no_floppy = 1;
    mc->no_cdrom = 1;
    mc->no_parallel = 1;
}

static void g9001_spi_host_class_init(ObjectClass *oc, const void *data)
{
    DEVICE_CLASS(oc)->user_creatable = false;
}

static const TypeInfo g9001_types[] = {
    {
        .name = TYPE_G9001_MACHINE,
        .parent = TYPE_MACHINE,
        .instance_size = sizeof(G9001MachineState),
        .instance_init = g9001_machine_instance_init,
        .instance_finalize = g9001_machine_instance_finalize,
        .class_init = g9001_machine_class_init,
    },
    {
        .name = TYPE_G9001_SPI_HOST,
        .parent = TYPE_DEVICE,
        .class_init = g9001_spi_host_class_init,
    },
};

DEFINE_TYPES(g9001_types)
