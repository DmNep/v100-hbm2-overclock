/* GV100 (Tesla V100) HBM2 clock control: hardware-independent logic.
 * Register map and write sequence: FBR-RAM-Downloader v100-unlock (MIT),
 * see NOTICE. */
#ifndef HBM_CORE_H
#define HBM_CORE_H

#include <stdint.h>

#define BAR0_SIZE      (16u << 20)
#define PMC_BOOT_0     0x000000u
#define BOOT0_GV100    0x140000a1u
#define PLL_COEFF_MC   0x98bc98u   /* write-only multicast to all partitions */
#define NO_READ_START  0x988000u   /* reading this window hangs the PRI ring */
#define NO_READ_END    0x98c000u
#define FBPA_COUNT     16
#define FBPA_CFG(i)    (0x903c90u + (uint32_t)(i) * 0x4000u)
#define FBPA_COEFF(i)  (0x903c98u + (uint32_t)(i) * 0x4000u)
#define CFG_PLL_LOCK   (1u << 5)
#define HBM_PLL_COUNT  8
#define CNT_LO(j)      (0x130034u + (uint32_t)(j) * 0x100u)
#define CNT_HI(j)      (0x130038u + (uint32_t)(j) * 0x100u)

/* MHz = 27 * NDIV / (MDIV=2 * PLDIV=1): one NDIV step is 13.5 MHz. */
/* Owner's limit for this machine: at most +10% over 877.5 MHz. */
#define NDIV_DEFAULT_MAX 71 /* 958.5 MHz, +9.2% */
#define NDIV_HARD_MAX  82   /* 1107.0 MHz */
#define KHZ_OF(ndiv)   (13500u * (unsigned)(ndiv))

#define LOCK_TIMEOUT_US   500000u
#define METER_WINDOW_US   500000u
#define METER_TOL_MHZ     1.0

typedef struct {
    void     *ctx;
    uint32_t (*read32)(void *ctx, uint32_t off);
    void     (*write32)(void *ctx, uint32_t off, uint32_t val);
    uint64_t (*now_us)(void *ctx);
    void     (*sleep_us)(void *ctx, uint32_t us);
} hbm_io;

typedef enum {
    HBM_OK = 0,
    HBM_ERR_CANARY,      /* not a GV100, or the register bus does not answer */
    HBM_ERR_PARTITION,   /* a partition is unlocked or returns a bus error */
    HBM_ERR_MIXED,       /* partitions disagree on the coefficient */
    HBM_ERR_DIVIDERS,    /* MDIV/PLDIV are not stock */
    HBM_ERR_RANGE,       /* requested NDIV is outside the allowed range */
    HBM_ERR_LOCK,        /* PLLs did not lock or readback differs */
    HBM_ERR_METER,       /* measured clock is not the programmed one */
    HBM_ERR_CHECK,       /* the caller's stability check failed */
    HBM_ERR_CLOCK_CHANGED, /* something else changed the clock during a check */
    HBM_ERR_STRANDED     /* could not go back: reboot the host */
} hbm_status;

const char *hbm_strerror(hbm_status s);

static inline unsigned hbm_ndiv(uint32_t coeff) { return (coeff >> 8) & 0xff; }

/* Read-only. All 16 partitions must be locked and agree, dividers stock. */
hbm_status hbm_survey(const hbm_io *io, uint32_t *coeff);

/* Read-only. Real clock of each HBM PLL from its DRAM cycle counter.
 * nvidia-smi keeps showing the stock clock, so this is the number to trust. */
hbm_status hbm_meter(const hbm_io *io, double mhz[HBM_PLL_COUNT]);

/* Move exactly one NDIV step up or down, verify lock, readback and the
 * measured clock. On failure the card is put back (or HBM_ERR_STRANDED). */
hbm_status hbm_step(const hbm_io *io, int direction, unsigned floor_ndiv,
                    unsigned ceil_ndiv, uint32_t *now);

/* Single steps until the card is at target. Stops at the first failure. */
hbm_status hbm_walk(const hbm_io *io, unsigned target, unsigned floor_ndiv,
                    unsigned ceil_ndiv);

/* Stability check run at each rung; returns 0 if the card is healthy. */
typedef int (*hbm_check_fn)(void *ctx, unsigned ndiv);

/* One rung at a time: step up, run check. A failed check steps back to the
 * last rung that passed. The starting clock is checked first, so a broken
 * test is not blamed on the overclock. *last_good is the NDIV that passed. */
hbm_status hbm_climb(const hbm_io *io, unsigned target, unsigned floor_ndiv,
                     unsigned ceil_ndiv, hbm_check_fn check, void *check_ctx,
                     unsigned *last_good);

#endif
