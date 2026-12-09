/* Core logic against a simulated GV100. Runs on any host, no GPU. */
#include "hbm_core.h"
#include <stdio.h>
#include <string.h>

typedef struct {
    uint32_t coeff[FBPA_COUNT];
    uint64_t now, counter[HBM_PLL_COUNT];
    uint32_t boot0;
    unsigned writes, max_jump;
    unsigned no_lock_at;    /* PLLs never lock at this NDIV */
    unsigned wrong_clock_at;/* PLLs lock but run at the old clock */
    unsigned hang_at;       /* register bus dies at this NDIV */
    int locked, bad_read;
    unsigned real_ndiv;
} sim;

static void sim_init(sim *s)
{
    memset(s, 0, sizeof *s);
    for (int i = 0; i < FBPA_COUNT; i++)
        s->coeff[i] = 0x14102;
    s->boot0 = BOOT0_GV100;
    s->locked = 1;
    s->real_ndiv = 65;
}

static void advance(sim *s, uint64_t us)
{
    s->now += us;
    for (int j = 0; j < HBM_PLL_COUNT; j++)
        s->counter[j] = (s->counter[j] + us * KHZ_OF(s->real_ndiv) / 1000) &
                        ((1ull << 36) - 1);
}

static uint32_t sim_read(void *ctx, uint32_t off)
{
    sim *s = ctx;
    if (off >= NO_READ_START && off < NO_READ_END)
        s->bad_read = 1;
    if (off == PMC_BOOT_0)
        return s->boot0;
    for (int i = 0; i < FBPA_COUNT; i++) {
        if (off == FBPA_CFG(i))
            return s->locked ? CFG_PLL_LOCK : 0;
        if (off == FBPA_COEFF(i))
            return s->coeff[i];
    }
    for (int j = 0; j < HBM_PLL_COUNT; j++) {
        if (off == CNT_LO(j))
            return (uint32_t)s->counter[j];
        if (off == CNT_HI(j))
            return (uint32_t)(s->counter[j] >> 32);
    }
    return 0xbad00100u;
}

static void sim_write(void *ctx, uint32_t off, uint32_t val)
{
    sim *s = ctx;
    if (off != PLL_COEFF_MC)
        return;
    s->writes++;
    unsigned n = hbm_ndiv(val), old = hbm_ndiv(s->coeff[0]);
    unsigned jump = n > old ? n - old : old - n;
    if (jump > s->max_jump)
        s->max_jump = jump;
    for (int i = 0; i < FBPA_COUNT; i++)
        s->coeff[i] = val;
    s->locked = n != s->no_lock_at;
    if (s->locked && n != s->wrong_clock_at)
        s->real_ndiv = n;
    if (n == s->hang_at)
        s->boot0 = 0xffffffffu;
}

static uint64_t sim_now(void *ctx) { return ((sim *)ctx)->now; }
static void sim_sleep(void *ctx, uint32_t us) { advance(ctx, us); }

typedef struct { unsigned fail_at, calls, seen[64]; } checker;

static int sim_check(void *ctx, unsigned ndiv)
{
    checker *c = ctx;
    if (c->calls < 64)
        c->seen[c->calls] = ndiv;
    c->calls++;
    return ndiv == c->fail_at ? -1 : 0;
}

static int failures;
#define CHECK(x) do { if (!(x)) { \
    printf("FAIL %s:%d %s\n", __func__, __LINE__, #x); failures++; } } while (0)

static sim s;
static hbm_io io = { &s, sim_read, sim_write, sim_now, sim_sleep };

static unsigned cur(void) { return hbm_ndiv(s.coeff[0]); }

static void test_step_up_down(void)
{
    uint32_t c;
    sim_init(&s);
    CHECK(hbm_step(&io, 1, 65, 78, &c) == HBM_OK);
    CHECK(hbm_ndiv(c) == 66 && cur() == 66 && s.writes == 1);
    CHECK(hbm_step(&io, -1, 65, 78, &c) == HBM_OK && cur() == 65);
    CHECK(hbm_step(&io, -1, 65, 78, &c) == HBM_ERR_RANGE && cur() == 65);
    CHECK(s.writes == 2 && !s.bad_read);
}

static void test_ceiling(void)
{
    sim_init(&s);
    CHECK(hbm_walk(&io, 78, 65, 78) == HBM_OK && cur() == 78);
    CHECK(hbm_step(&io, 1, 65, 78, NULL) == HBM_ERR_RANGE && cur() == 78);
    CHECK(hbm_walk(&io, 82, 65, 200) == HBM_OK && cur() == 82);
    CHECK(hbm_step(&io, 1, 65, 200, NULL) == HBM_ERR_RANGE && cur() == 82);
    /* restore works from above the default ceiling, one step at a time */
    CHECK(hbm_walk(&io, 65, 65, 78) == HBM_OK && cur() == 65);
    CHECK(s.max_jump == 1);
}

static void test_climb_all_pass(void)
{
    checker c = { 0 };
    unsigned good;
    sim_init(&s);
    CHECK(hbm_climb(&io, 70, 65, 78, sim_check, &c, &good) == HBM_OK);
    CHECK(good == 70 && cur() == 70 && s.max_jump == 1);
    CHECK(c.calls == 6 && c.seen[0] == 65 && c.seen[5] == 70);
}

static void test_climb_check_fails(void)
{
    checker c = { 0 };
    unsigned good;
    c.fail_at = 72;
    sim_init(&s);
    CHECK(hbm_climb(&io, 78, 65, 78, sim_check, &c, &good) == HBM_ERR_CHECK);
    CHECK(good == 71 && cur() == 71 && s.max_jump == 1);
}

static void test_climb_baseline_fails_writes_nothing(void)
{
    checker c = { 0 };
    unsigned good;
    c.fail_at = 65;
    sim_init(&s);
    CHECK(hbm_climb(&io, 78, 65, 78, sim_check, &c, &good) == HBM_ERR_CHECK);
    CHECK(good == 0 && s.writes == 0);
}

/* A "driver" that puts the stock clock back while the test runs. */
static int resetting_check(void *ctx, unsigned ndiv)
{
    sim *card = ctx;
    if (ndiv == 68) {
        for (int i = 0; i < FBPA_COUNT; i++)
            card->coeff[i] = 0x14102;
        card->real_ndiv = 65;
    }
    return 0;
}

/* Registers keep the new value while the real clock drops back. */
static int silently_slowing_check(void *ctx, unsigned ndiv)
{
    if (ndiv == 68)
        ((sim *)ctx)->real_ndiv = 65;
    return 0;
}

static void test_climb_clock_reset_is_not_a_pass(void)
{
    unsigned good;
    sim_init(&s);
    CHECK(hbm_climb(&io, 70, 65, 78, resetting_check, &s, &good) ==
          HBM_ERR_CLOCK_CHANGED);
    CHECK(good == 67);
    sim_init(&s);
    CHECK(hbm_climb(&io, 70, 65, 78, silently_slowing_check, &s, &good) ==
          HBM_ERR_CLOCK_CHANGED);
    CHECK(good == 67);
}

static void test_climb_range(void)
{
    checker c = { 0 };
    unsigned good;
    sim_init(&s);
    CHECK(hbm_climb(&io, 80, 65, 78, sim_check, &c, &good) == HBM_ERR_RANGE);
    CHECK(s.writes == 0 && c.calls == 0);
}

static void test_no_lock_rolls_back(void)
{
    sim_init(&s);
    s.no_lock_at = 68;
    CHECK(hbm_walk(&io, 70, 65, 78) == HBM_ERR_LOCK);
    CHECK(cur() == 67 && s.locked);
}

static void test_meter_catches_wrong_clock(void)
{
    sim_init(&s);
    s.wrong_clock_at = 66;
    CHECK(hbm_step(&io, 1, 65, 78, NULL) == HBM_ERR_METER && cur() == 65);
}

static void test_hung_bus_is_stranded_and_not_written(void)
{
    sim_init(&s);
    s.hang_at = 66;
    CHECK(hbm_step(&io, 1, 65, 78, NULL) == HBM_ERR_STRANDED);
    CHECK(s.writes == 1);
}

static void test_refuses_unknown_state(void)
{
    sim_init(&s);
    s.boot0 = 0x162000a1u;
    CHECK(hbm_step(&io, 1, 65, 78, NULL) == HBM_ERR_CANARY && s.writes == 0);
    sim_init(&s);
    s.coeff[5] = 0x14202;
    CHECK(hbm_step(&io, 1, 65, 78, NULL) == HBM_ERR_MIXED && s.writes == 0);
    sim_init(&s);
    for (int i = 0; i < FBPA_COUNT; i++)
        s.coeff[i] = 0x14101;
    CHECK(hbm_step(&io, 1, 65, 78, NULL) == HBM_ERR_DIVIDERS && s.writes == 0);
    sim_init(&s);
    s.locked = 0;
    CHECK(hbm_step(&io, 1, 65, 78, NULL) == HBM_ERR_PARTITION && s.writes == 0);
}

static void test_meter_across_counter_wrap(void)
{
    double mhz[HBM_PLL_COUNT];
    sim_init(&s);
    for (int j = 0; j < HBM_PLL_COUNT; j++)
        s.counter[j] = (1ull << 36) - 1000;
    CHECK(hbm_meter(&io, mhz) == HBM_OK);
    CHECK(mhz[0] > 877.0 && mhz[0] < 878.0);
}

static void test_default_ceiling_is_within_ten_percent(void)
{
    checker c = { 0 };
    unsigned good;
    CHECK(KHZ_OF(NDIV_DEFAULT_MAX) <= 877500u * 11 / 10);
    CHECK(KHZ_OF(NDIV_DEFAULT_MAX + 1) > 877500u * 11 / 10);
    sim_init(&s);
    CHECK(hbm_climb(&io, 72, 65, NDIV_DEFAULT_MAX, sim_check, &c, &good) ==
          HBM_ERR_RANGE && s.writes == 0);
    CHECK(hbm_walk(&io, 72, 65, NDIV_DEFAULT_MAX) == HBM_ERR_RANGE);
    CHECK(cur() == NDIV_DEFAULT_MAX);
}

int main(void)
{
    test_step_up_down();
    test_ceiling();
    test_default_ceiling_is_within_ten_percent();
    test_climb_all_pass();
    test_climb_check_fails();
    test_climb_baseline_fails_writes_nothing();
    test_climb_range();
    test_climb_clock_reset_is_not_a_pass();
    test_no_lock_rolls_back();
    test_meter_catches_wrong_clock();
    test_hung_bus_is_stranded_and_not_written();
    test_refuses_unknown_state();
    test_meter_across_counter_wrap();
    printf(failures ? "%d failure(s)\n" : "all tests passed\n", failures);
    return failures != 0;
}
