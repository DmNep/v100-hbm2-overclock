/* Test build only. Each fake card keeps its NDIV in a file, so it survives
 * between runs like a real card does between commands. */
typedef struct { uint32_t ndiv; } sim_state;

static uint32_t sim_read(void *ctx, uint32_t off)
{
    sim_state *s = ctx;
    uint64_t cnt = (mm_now_us(NULL) * KHZ_OF(s->ndiv) / 1000) & ((1ull << 36) - 1);
    if (off == PMC_BOOT_0)
        return BOOT0_GV100;
    for (int i = 0; i < FBPA_COUNT; i++) {
        if (off == FBPA_CFG(i))
            return CFG_PLL_LOCK;
        if (off == FBPA_COEFF(i))
            return 0x10002u | (s->ndiv << 8);
    }
    for (int j = 0; j < HBM_PLL_COUNT; j++) {
        if (off == CNT_LO(j))
            return (uint32_t)cnt;
        if (off == CNT_HI(j))
            return (uint32_t)(cnt >> 32);
    }
    return 0xbad00100u;
}

static void sim_write(void *ctx, uint32_t off, uint32_t val)
{
    if (off == PLL_COEFF_MC)
        ((sim_state *)ctx)->ndiv = hbm_ndiv(val);
}

static int open_card(const char *bdf, int writable, hbm_io *io)
{
    char path[256];
    snprintf(path, sizeof path, SYSFS "/%s/ndiv", bdf);
    int fd = open(path, O_RDWR);
    if (fd < 0)
        return -1;
    (void)writable;
    void *map = mmap(NULL, sizeof(sim_state), PROT_READ | PROT_WRITE,
                     MAP_SHARED, fd, 0);
    close(fd);
    if (map == MAP_FAILED)
        return -1;
    *io = (hbm_io){ map, sim_read, sim_write, mm_now_us, mm_sleep_us };
    return 0;
}
