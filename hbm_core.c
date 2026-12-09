#include "hbm_core.h"

#define LOCK_POLL_US  20u
#define COUNTER_MASK  ((1ull << 36) - 1)
#define MAX_READ_SPAN_US 50u
#define READ_TRIES    5

const char *hbm_strerror(hbm_status s)
{
    switch (s) {
    case HBM_OK:            return "ok";
    case HBM_ERR_CANARY:    return "not a GV100 or the register bus does not answer";
    case HBM_ERR_PARTITION: return "a memory partition is unlocked or returns a bus error";
    case HBM_ERR_MIXED:     return "memory partitions disagree on the PLL coefficient";
    case HBM_ERR_DIVIDERS:  return "PLL dividers are not stock";
    case HBM_ERR_RANGE:     return "NDIV outside the allowed range";
    case HBM_ERR_LOCK:      return "PLLs did not lock or readback differs";
    case HBM_ERR_METER:     return "measured clock differs from the programmed one";
    case HBM_ERR_CHECK:     return "stability check failed";
    case HBM_ERR_CLOCK_CHANGED:
        return "clock changed during the test, so the rung was not tested";
    case HBM_ERR_STRANDED:return "could not restore the previous clock: REBOOT THE HOST";
    }
    return "unknown";
}

/* All-ones or 0xBADxxxxx is not a register value. */
static int bus_error(uint32_t v)
{
    return v == 0xffffffffu || (v & 0xfff00000u) == 0xbad00000u;
}

static int rd(const hbm_io *io, uint32_t off, uint32_t *v)
{
    if ((off & 3) || off > BAR0_SIZE - 4)
        return -1;
    if (off >= NO_READ_START && off < NO_READ_END)
        return -1;
    *v = io->read32(io->ctx, off);
    return 0;
}

static int canary(const hbm_io *io)
{
    uint32_t v;
    return rd(io, PMC_BOOT_0, &v) == 0 && v == BOOT0_GV100;
}

hbm_status hbm_survey(const hbm_io *io, uint32_t *coeff)
{
    uint32_t first = 0;
    if (!canary(io))
        return HBM_ERR_CANARY;
    for (int i = 0; i < FBPA_COUNT; i++) {
        uint32_t cfg, c;
        if (rd(io, FBPA_CFG(i), &cfg) || rd(io, FBPA_COEFF(i), &c) ||
            bus_error(cfg) || bus_error(c) || !(cfg & CFG_PLL_LOCK))
            return HBM_ERR_PARTITION;
        if (i == 0)
            first = c;
        else if (c != first)
            return HBM_ERR_MIXED;
    }
    if (!canary(io))
        return HBM_ERR_CANARY;
    if ((first & 0xff) != 2 || ((first >> 16) & 0x3f) != 1)
        return HBM_ERR_DIVIDERS;
    *coeff = first;
    return HBM_OK;
}

static int all_locked(const hbm_io *io)
{
    for (int i = 0; i < FBPA_COUNT; i++) {
        uint32_t cfg;
        if (rd(io, FBPA_CFG(i), &cfg) || bus_error(cfg) || !(cfg & CFG_PLL_LOCK))
            return 0;
    }
    return 1;
}

/* One multicast write, wait for lock, confirm the coefficient stuck. */
static hbm_status program(const hbm_io *io, uint32_t coeff)
{
    uint32_t tmp, now;
    if (!canary(io))                      /* never write into a hung bus */
        return HBM_ERR_CANARY;
    uint64_t start = io->now_us(io->ctx);
    io->write32(io->ctx, PLL_COEFF_MC, coeff);
    if (rd(io, FBPA_COEFF(0), &tmp))      /* read back through the same block */
        return HBM_ERR_PARTITION;
    if (!canary(io))
        return HBM_ERR_CANARY;
    while (!all_locked(io)) {
        if (io->now_us(io->ctx) - start >= LOCK_TIMEOUT_US)
            return HBM_ERR_LOCK;
        io->sleep_us(io->ctx, LOCK_POLL_US);
    }
    hbm_status s = hbm_survey(io, &now);
    if (s != HBM_OK)
        return s;
    return now == coeff ? HBM_OK : HBM_ERR_LOCK;
}

/* High, low, high: if the high bits moved, the low word wrapped. */
static int read_counter(const hbm_io *io, int j, uint64_t *out)
{
    uint32_t hi0, lo, hi;
    if (rd(io, CNT_HI(j), &hi0) || rd(io, CNT_LO(j), &lo) || rd(io, CNT_HI(j), &hi))
        return -1;
    if (hi != hi0 && rd(io, CNT_LO(j), &lo))
        return -1;
    *out = ((uint64_t)(hi & 0xf) << 32) | lo;
    return 0;
}

/* A read that took too long was interrupted: its timestamp is uncertain. */
static int timed_counter(const hbm_io *io, int j, uint64_t *count, uint64_t *at)
{
    for (int t = 0; t < READ_TRIES; t++) {
        uint64_t before = io->now_us(io->ctx);
        if (read_counter(io, j, count))
            return -1;
        uint64_t span = io->now_us(io->ctx) - before;
        *at = before + span / 2;
        if (span <= MAX_READ_SPAN_US)
            break;
    }
    return 0;
}

hbm_status hbm_meter(const hbm_io *io, double mhz[HBM_PLL_COUNT])
{
    uint64_t c0[HBM_PLL_COUNT], t0[HBM_PLL_COUNT];
    if (!canary(io))
        return HBM_ERR_CANARY;
    for (int j = 0; j < HBM_PLL_COUNT; j++)
        if (timed_counter(io, j, &c0[j], &t0[j]))
            return HBM_ERR_METER;
    io->sleep_us(io->ctx, METER_WINDOW_US);
    for (int j = 0; j < HBM_PLL_COUNT; j++) {
        uint64_t c1, t1;
        if (timed_counter(io, j, &c1, &t1) || t1 <= t0[j])
            return HBM_ERR_METER;
        mhz[j] = (double)((c1 - c0[j]) & COUNTER_MASK) / (double)(t1 - t0[j]);
    }
    return canary(io) ? HBM_OK : HBM_ERR_CANARY;
}

static hbm_status meter_matches(const hbm_io *io, unsigned ndiv)
{
    double mhz[HBM_PLL_COUNT];
    hbm_status s = hbm_meter(io, mhz);
    if (s != HBM_OK)
        return s;
    double want = KHZ_OF(ndiv) / 1000.0;
    for (int j = 0; j < HBM_PLL_COUNT; j++)
        if (mhz[j] < want - METER_TOL_MHZ || mhz[j] > want + METER_TOL_MHZ)
            return HBM_ERR_METER;
    return HBM_OK;
}

hbm_status hbm_step(const hbm_io *io, int direction, unsigned floor_ndiv,
                    unsigned ceil_ndiv, uint32_t *now)
{
    uint32_t from;
    hbm_status s = hbm_survey(io, &from);
    if (s != HBM_OK)
        return s;
    if (now)
        *now = from;
    int next = (int)hbm_ndiv(from) + (direction > 0 ? 1 : -1);
    if (ceil_ndiv > NDIV_HARD_MAX)
        ceil_ndiv = NDIV_HARD_MAX;
    /* Going down is always allowed towards the range, never below the floor. */
    if (next < (int)floor_ndiv || (direction > 0 && next > (int)ceil_ndiv))
        return HBM_ERR_RANGE;
    uint32_t to = (from & ~0xff00u) | ((uint32_t)next << 8);

    s = program(io, to);
    if (s == HBM_OK)
        s = meter_matches(io, (unsigned)next);
    if (s == HBM_OK) {
        if (now)
            *now = to;
        return HBM_OK;
    }
    /* A dead bus cannot be written to. */
    if (s == HBM_ERR_CANARY || program(io, from) != HBM_OK)
        return HBM_ERR_STRANDED;
    return s;
}

hbm_status hbm_walk(const hbm_io *io, unsigned target, unsigned floor_ndiv,
                    unsigned ceil_ndiv)
{
    uint32_t c;
    hbm_status s = hbm_survey(io, &c);
    if (s != HBM_OK)
        return s;
    while (hbm_ndiv(c) != target) {
        s = hbm_step(io, target > hbm_ndiv(c) ? 1 : -1, floor_ndiv, ceil_ndiv, &c);
        if (s != HBM_OK)
            return s;
    }
    return HBM_OK;
}

hbm_status hbm_climb(const hbm_io *io, unsigned target, unsigned floor_ndiv,
                     unsigned ceil_ndiv, hbm_check_fn check, void *check_ctx,
                     unsigned *last_good)
{
    uint32_t c;
    *last_good = 0;
    hbm_status s = hbm_survey(io, &c);
    if (s != HBM_OK)
        return s;
    if (target > ceil_ndiv || target > NDIV_HARD_MAX || target < hbm_ndiv(c))
        return HBM_ERR_RANGE;
    if (check(check_ctx, hbm_ndiv(c)) != 0)
        return HBM_ERR_CHECK;             /* nothing was written */
    *last_good = hbm_ndiv(c);
    while (*last_good < target) {
        s = hbm_step(io, 1, floor_ndiv, ceil_ndiv, &c);
        if (s != HBM_OK)
            return s;
        if (check(check_ctx, hbm_ndiv(c)) != 0) {
            s = hbm_walk(io, *last_good, floor_ndiv, NDIV_HARD_MAX);
            /* Any failure on the way back leaves a bad clock in place. */
            return s == HBM_OK ? HBM_ERR_CHECK : HBM_ERR_STRANDED;
        }
        /* The pass counts only if the clock is still there: a driver that
         * reset it during the test would have tested the wrong clock. */
        uint32_t after;
        s = hbm_survey(io, &after);
        if (s != HBM_OK)
            return HBM_ERR_STRANDED;
        if (after != c || meter_matches(io, hbm_ndiv(c)) != HBM_OK)
            return HBM_ERR_CLOCK_CHANGED;
        *last_good = hbm_ndiv(c);
    }
    return HBM_OK;
}
