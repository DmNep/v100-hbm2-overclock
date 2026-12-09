/* v100-hbm2-overclock: raise Tesla V100 HBM2 clock in single 13.5 MHz steps.
 * Linux only (ppc64le or x86_64, little-endian). Needs root. */
#define _GNU_SOURCE
#include "hbm_core.h"
#include "hbm_fleet.h"

#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "GPU registers are little-endian; big-endian hosts are not supported"
#endif

#ifndef HBM_OC_SIM
#define SYSFS "/sys/bus/pci/devices"
#define LOCK_PATH "/run/v100-hbm2-overclock.lock"
#define STATE_DIR "/var/lib/v100-hbm2-overclock"
#endif
#define PROFILE_PATH STATE_DIR "/profiles"

static volatile sig_atomic_t interrupted;
static void on_signal(int sig) { (void)sig; interrupted = 1; }

/* ---- MMIO ---------------------------------------------------------------- */

static inline void io_barrier(void)
{
#if defined(__powerpc64__)
    __asm__ __volatile__("sync" ::: "memory");
#else
    __sync_synchronize();
#endif
}

static uint32_t mm_read32(void *ctx, uint32_t off)
{
    volatile uint32_t *p = (volatile uint32_t *)((volatile uint8_t *)ctx + off);
    io_barrier();
    uint32_t v = *p;
    io_barrier();
    return v;
}

static void mm_write32(void *ctx, uint32_t off, uint32_t val)
{
    volatile uint32_t *p = (volatile uint32_t *)((volatile uint8_t *)ctx + off);
    io_barrier();
    *p = val;
    io_barrier();
}

static uint64_t mm_now_us(void *ctx)
{
    (void)ctx;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC_RAW, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

static void mm_sleep_us(void *ctx, uint32_t us)
{
    (void)ctx;
    struct timespec t = { us / 1000000u, (long)(us % 1000000u) * 1000L };
    while (nanosleep(&t, &t) != 0)
        ;
}

/* ---- Cards --------------------------------------------------------------- */

typedef struct { unsigned id; const char *name; unsigned stock_ndiv; } model;

static const model MODELS[] = {
    {0x1db0, "V100-SXM2-16GB", 65}, {0x1db1, "V100-SXM2-16GB", 65},
    {0x1db2, "V100-DGXS-16GB", 65}, {0x1db3, "V100-FHHL-16GB", 60},
    {0x1db4, "V100-PCIE-16GB", 65}, {0x1db5, "V100-SXM2-32GB", 65},
    {0x1db6, "V100-PCIE-32GB", 65}, {0x1db7, "V100-DGXS-32GB", 65},
    {0x1db8, "V100-SXM3-32GB", 65}, {0x1dbd, "V100-DGX1-V", 65},
    {0x1df0, "V100-PG500-216", 65}, {0x1df2, "V100-PG503-216", 65},
    {0x1df5, "V100-SXM2-16GB", 65}, {0x1df6, "V100S-PCIE-32GB", 82},
};

static int read_hex_file(const char *bdf, const char *name, unsigned *out)
{
    char path[256];
    snprintf(path, sizeof path, SYSFS "/%s/%s", bdf, name);
    FILE *f = fopen(path, "r");
    if (!f)
        return -1;
    int ok = fscanf(f, "%x", out) == 1;
    fclose(f);
    return ok ? 0 : -1;
}

static const model *card_model(const char *bdf)
{
    unsigned vendor, device;
    if (read_hex_file(bdf, "vendor", &vendor) || vendor != 0x10de ||
        read_hex_file(bdf, "device", &device))
        return NULL;
    for (size_t i = 0; i < sizeof MODELS / sizeof MODELS[0]; i++)
        if (MODELS[i].id == device)
            return &MODELS[i];
    return NULL;
}

/* dddd:bb:dd.f. Also keeps shell metacharacters out of nvidia-smi calls. */
static int valid_bdf(const char *s)
{
    static const char shape[] = "xxxx:xx:xx.x";
    if (strlen(s) != sizeof shape - 1)
        return 0;
    for (size_t i = 0; shape[i]; i++)
        if (shape[i] == 'x' ? !isxdigit((unsigned char)s[i]) : s[i] != shape[i])
            return 0;
    return 1;
}

#ifdef HBM_OC_SIM
#define CARD_MAP_SIZE sizeof(uint32_t)
#else
#define CARD_MAP_SIZE BAR0_SIZE
#endif

static void close_card(const hbm_io *io) { munmap(io->ctx, CARD_MAP_SIZE); }

#ifdef HBM_OC_SIM
#include "sim_card.h" /* test build: a fake card instead of BAR0 */
#else
static int open_card(const char *bdf, int writable, hbm_io *io)
{
    char path[256];
    struct stat st;
    snprintf(path, sizeof path, SYSFS "/%s/resource0", bdf);
    int fd = open(path, (writable ? O_RDWR : O_RDONLY) | O_SYNC);
    if (fd < 0) {
        perror(path);
        return -1;
    }
    if (fstat(fd, &st) || st.st_size < (off_t)BAR0_SIZE) {
        fprintf(stderr, "%s: BAR0 is smaller than 16 MiB\n", path);
        close(fd);
        return -1;
    }
    void *map = mmap(NULL, BAR0_SIZE, PROT_READ | (writable ? PROT_WRITE : 0),
                     MAP_SHARED, fd, 0);
    close(fd);
    if (map == MAP_FAILED) {
        perror("mmap BAR0 (kernel lockdown can forbid this)");
        return -1;
    }
    *io = (hbm_io){ map, mm_read32, mm_write32, mm_now_us, mm_sleep_us };
    return 0;
}
#endif

/* ---- Health data from nvidia-smi ----------------------------------------- */

static int read_health(const char *bdf, hbm_health *h)
{
    char cmd[512], line[256], a[64], b[64], c[64];
    snprintf(cmd, sizeof cmd,
             "timeout 20 nvidia-smi -i %s --query-gpu=temperature.memory,"
             "ecc.errors.corrected.volatile.total,"
             "ecc.errors.uncorrected.volatile.total "
             "--format=csv,noheader,nounits", bdf);
    FILE *p = popen(cmd, "r");
    if (!p)
        return -1;
    int got = fgets(line, sizeof line, p) != NULL;
    if (pclose(p) != 0 || !got ||
        sscanf(line, " %63[^,], %63[^,], %63[^\n]", a, b, c) != 3)
        return -1;
    char *end;
    h->temp = (int)strtol(a, &end, 10);
    if (end == a)
        return -1;
    char *eb, *ec;
    h->corrected = strtoll(b, &eb, 10);
    h->uncorrected = strtoll(c, &ec, 10);
    h->has_ecc = eb != b && ec != c;
    return 0;
}

/* ---- Stability check ----------------------------------------------------- */

typedef struct {
    const char *bdf, *test;
    unsigned min_seconds;
    int max_temp, require_ecc;
} check_cfg;

static void kill_group(pid_t pid)
{
    int status;
    kill(-pid, SIGKILL);
    while (waitpid(pid, &status, 0) < 0 && !interrupted)
        ;
}

/* Runs the test once, watching temperature while it runs. */
static int run_test_once(const check_cfg *c, int *peak)
{
    pid_t pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        setpgid(0, 0);
        signal(SIGPIPE, SIG_DFL);
        setenv("HBM_OC_BDF", c->bdf, 1);
        execl("/bin/sh", "sh", "-c", c->test, (char *)NULL);
        _exit(127);
    }
    setpgid(pid, pid);
    for (unsigned tick = 0;; tick++) {
        int status;
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid)
            return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
        if (interrupted) {
            kill_group(pid);
            return -1;
        }
        if (tick % 10 == 0) {
            hbm_health h;
            if (read_health(c->bdf, &h)) {
                printf("  cannot read temperature, stopping the test\n");
                kill_group(pid);
                return -1;
            }
            if (h.temp > *peak)
                *peak = h.temp;
            if (h.temp > c->max_temp) {
                printf("  HBM %d C is above the %d C limit\n", h.temp, c->max_temp);
                kill_group(pid);
                return -1;
            }
        }
        usleep(200000);
    }
}

static int check_rung(void *ctx, unsigned ndiv)
{
    const check_cfg *c = ctx;
    hbm_health before, after;
    int peak = 0;
    printf("NDIV %u (%.1f MHz): testing for at least %u s\n",
           ndiv, KHZ_OF(ndiv) / 1000.0, c->min_seconds);
    fflush(stdout);
    if (interrupted || read_health(c->bdf, &before)) {
        printf("  interrupted or nvidia-smi gives no temperature\n");
        return -1;
    }
    if (c->require_ecc && !before.has_ecc) {
        printf("  no ECC counters (ECC off?). Enable ECC or pass --no-ecc-check\n");
        return -1;
    }
    uint64_t start = mm_now_us(NULL);
    do {
        if (run_test_once(c, &peak)) {
            printf("  FAIL: test did not pass\n");
            return -1;
        }
    } while (mm_now_us(NULL) - start < (uint64_t)c->min_seconds * 1000000u);

    if (read_health(c->bdf, &after)) {
        printf("  FAIL: nvidia-smi stopped answering\n");
        return -1;
    }
    if (c->require_ecc) {
        if (!after.has_ecc || after.corrected != before.corrected ||
            after.uncorrected != before.uncorrected) {
            printf("  FAIL: ECC corrected %lld -> %lld, uncorrected %lld -> %lld\n",
                   before.corrected, after.corrected,
                   before.uncorrected, after.uncorrected);
            return -1;
        }
    }
    if (after.temp > peak)
        peak = after.temp;
    if (peak > c->max_temp) {
        printf("  FAIL: HBM reached %d C\n", peak);
        return -1;
    }
    printf("  pass, peak HBM %d C\n", peak);
    fflush(stdout);
    return 0;
}

/* ---- All cards and profiles ---------------------------------------------- */

typedef struct { char bdf[16]; const model *m; } card;

static int by_bdf(const void *a, const void *b)
{
    return strcmp(((const card *)a)->bdf, ((const card *)b)->bdf);
}

/* The V100 cards, in bus order. Only `only` if it is not NULL. */
static int find_cards(card *out, int max, const char *only)
{
    DIR *d = opendir(SYSFS);
    if (!d) {
        perror(SYSFS);
        return 0;
    }
    struct dirent *e;
    int n = 0;
    while ((e = readdir(d)) != NULL && n < max) {
        const model *m;
        if (!valid_bdf(e->d_name) || (only && strcmp(only, e->d_name)) ||
            !(m = card_model(e->d_name)))
            continue;
        memcpy(out[n].bdf, e->d_name, 13);
        out[n++].m = m;
    }
    closedir(d);
    qsort(out, (size_t)n, sizeof *out, by_bdf);
    return n;
}

static int read_uuid(const char *bdf, char uuid[HBM_UUID_LEN])
{
    char cmd[256], line[128];
    snprintf(cmd, sizeof cmd, "timeout 20 nvidia-smi -i %s "
             "--query-gpu=uuid --format=csv,noheader", bdf);
    FILE *p = popen(cmd, "r");
    if (!p)
        return -1;
    int got = fgets(line, sizeof line, p) != NULL;
    if (pclose(p) != 0 || !got)
        return -1;
    line[strcspn(line, " \r\n")] = 0;
    if (strlen(line) >= HBM_UUID_LEN)
        return -1;
    strcpy(uuid, line);
    return 0;
}

static void load_profiles(hbm_profiles *set)
{
    char line[160];
    set->n = 0;
    FILE *f = fopen(PROFILE_PATH, "r");
    if (!f)
        return;
    while (fgets(line, sizeof line, f)) {
        hbm_profile p;
        if (!hbm_profile_parse(line, &p))
            hbm_profiles_put(set, p.uuid, p.ndiv, p.failed);
    }
    fclose(f);
}

/* Written to a temporary file first, so a power cut cannot truncate it. */
static int save_profile(const char *uuid, unsigned ndiv, int failed)
{
    static hbm_profiles set;
    load_profiles(&set);
    if (hbm_profiles_put(&set, uuid, ndiv, failed))
        return -1;
    mkdir(STATE_DIR, 0755);
    FILE *f = fopen(PROFILE_PATH ".tmp", "w");
    if (!f) {
        perror(PROFILE_PATH);
        return -1;
    }
    for (size_t i = 0; i < set.n; i++) {
        char line[160];
        if (!hbm_profile_format(&set.p[i], line, sizeof line))
            fputs(line, f);
    }
    int ok = !fflush(f) && !fsync(fileno(f));
    ok = !fclose(f) && ok;
    if (!ok || rename(PROFILE_PATH ".tmp", PROFILE_PATH)) {
        perror(PROFILE_PATH);
        return -1;
    }
    return 0;
}

static int take_lock(void)
{
    int fd = open(LOCK_PATH, O_CREAT | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd >= 0 && flock(fd, LOCK_EX | LOCK_NB)) {
        close(fd);
        fd = -1;
    }
    return fd;
}

/* Walks one card to ndiv (stock to go back). */
static hbm_status set_card(const card *c, unsigned ndiv)
{
    hbm_io io;
    if (open_card(c->bdf, 1, &io))
        return HBM_ERR_CANARY;
    unsigned ceil = ndiv > c->m->stock_ndiv ? ndiv : NDIV_HARD_MAX;
    hbm_status s = hbm_walk(&io, ndiv, c->m->stock_ndiv, ceil);
    close_card(&io);
    if (s == HBM_OK)
        printf("%s: set to %.1f MHz\n", c->bdf, KHZ_OF(ndiv) / 1000.0);
    else
        printf("%s: %s (wanted %.1f MHz)\n", c->bdf, hbm_strerror(s),
               KHZ_OF(ndiv) / 1000.0);
    fflush(stdout);
    return s;
}

typedef struct {
    const char *test;
    unsigned to, max_ndiv, min_seconds;
    int max_temp, require_ecc, retest;
} boost_cfg;

/* The memory test installed next to this program. */
static int default_test(char *out, size_t len)
{
    char self[512];
    ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
    if (n <= 0)
        return -1;
    self[n] = 0;
    char *slash = strrchr(self, '/');
    if (!slash || strchr(self, '\''))
        return -1;
    *slash = 0;
    char path[600];
    snprintf(path, sizeof path, "%s/v100-hbm2-memtest", self);
    if (access(path, X_OK))
        return -1;
    int w = snprintf(out, len, "'%s'", path);
    return w > 0 && (size_t)w < len ? 0 : -1;
}

/* Returns 0 on success, 3 if a card failed, 4 if one is stranded. */
static int boost_card(const card *c, const boost_cfg *b)
{
    unsigned stock = c->m->stock_ndiv;
    unsigned ceil = b->max_ndiv ? b->max_ndiv : hbm_default_target(stock);
    unsigned target = b->to ? b->to : ceil;
    char uuid[HBM_UUID_LEN];
    static hbm_profiles set;

    printf("== %s %s\n", c->bdf, c->m->name);
    if (target > ceil) {
        printf("  NDIV %u is above the ceiling %u; pass --max-ndiv to allow it\n",
               target, ceil);
        return 3;
    }
    if (target <= stock) {
        printf("  nothing to gain: stock is already NDIV %u\n", stock);
        return 0;
    }
    if (read_uuid(c->bdf, uuid)) {
        printf("  nvidia-smi gives no UUID\n");
        return 3;
    }
    load_profiles(&set);
    hbm_profile *p = hbm_profiles_find(&set, uuid);
    if (p && !b->retest) {
        if (p->failed) {
            printf("  the guard marked this card as failed; --retest to try again\n");
            return 3;
        }
        if (p->ndiv >= target) {
            printf("  already tested up to NDIV %u, applying %u\n", p->ndiv, target);
            hbm_status s = set_card(c, target);
            return s == HBM_OK ? 0 : s == HBM_ERR_STRANDED ? 4 : 3;
        }
    }

    hbm_io io;
    if (open_card(c->bdf, 1, &io))
        return 3;
    check_cfg k = { c->bdf, b->test, b->min_seconds, b->max_temp, b->require_ecc };
    unsigned good = 0;
    hbm_status s = hbm_climb(&io, target, stock, ceil, check_rung, &k, &good);
    close_card(&io);
    if (s != HBM_OK)
        printf("  %s\n", hbm_strerror(s));
    if (s == HBM_ERR_STRANDED)
        return 4;
    if (good > stock) {
        if (save_profile(uuid, good, 0))
            return 3;
        printf("  profile saved: %.1f MHz\n", KHZ_OF(good) / 1000.0);
    }
    return s == HBM_OK ? 0 : 3;
}

static int run_boost(const card *cards, int n, const boost_cfg *b)
{
    int worst = 0;
    for (int i = 0; i < n && !interrupted; i++) {
        int r = boost_card(&cards[i], b);
        if (r > worst)
            worst = r;
        if (r == 4)
            break;
    }
    return interrupted && !worst ? 3 : worst;
}

/* Sets every card that has a good profile. Meant for boot. */
static int run_apply(const card *cards, int n)
{
    static hbm_profiles set;
    int worst = 0;
    load_profiles(&set);
    for (int i = 0; i < n && !interrupted; i++) {
        char uuid[HBM_UUID_LEN];
        /* At boot the driver may still be starting: wait up to 2 minutes. */
        int rc = read_uuid(cards[i].bdf, uuid);
        for (int tries = 0; rc && tries < 40 && !interrupted; tries++) {
            sleep(3);
            rc = read_uuid(cards[i].bdf, uuid);
        }
        if (rc) {
            printf("%s: nvidia-smi gives no UUID\n", cards[i].bdf);
            worst = 3;
            continue;
        }
        hbm_profile *p = hbm_profiles_find(&set, uuid);
        if (!p || p->failed) {
            printf("%s: %s, left at stock\n", cards[i].bdf,
                   p ? "marked as failed" : "no profile");
            continue;
        }
        hbm_status s = set_card(&cards[i], p->ndiv);
        if (s == HBM_ERR_STRANDED)
            return 4;
        if (s != HBM_OK)
            worst = 3;
    }
    return worst;
}

static int run_restore(const card *cards, int n)
{
    int worst = 0;
    for (int i = 0; i < n; i++) {
        hbm_status s = set_card(&cards[i], cards[i].m->stock_ndiv);
        if (s == HBM_ERR_STRANDED)
            worst = 4;
        else if (s != HBM_OK && !worst)
            worst = 3;
    }
    return worst;
}

/* Watches boosted cards. On trouble: back to stock, profile marked failed.
 * The lock is held only while working, so other commands stay usable. */
static int run_guard(const card *cards, int n, unsigned interval, int max_temp,
                     int require_ecc)
{
    static hbm_profiles set;
    static char uuid[HBM_MAX_PROFILES][HBM_UUID_LEN];
    static hbm_health base[HBM_MAX_PROFILES];
    static int have_base[HBM_MAX_PROFILES], tripped[HBM_MAX_PROFILES];

    printf("guard: %d card(s), every %u s, limit %d C\n", n, interval, max_temp);
    while (!interrupted) {
        for (int i = 0; i < n && !interrupted; i++) {
            if (tripped[i])
                continue;
            if (!uuid[i][0] && read_uuid(cards[i].bdf, uuid[i]))
                uuid[i][0] = 0;
            load_profiles(&set);
            hbm_profile *p = uuid[i][0] ? hbm_profiles_find(&set, uuid[i]) : NULL;
            hbm_health now;
            const char *why = NULL;
            if (read_health(cards[i].bdf, &now)) {
                why = "nvidia-smi stopped answering";
            } else {
                if (!have_base[i]) {
                    base[i] = now;
                    base[i].uncorrected = 0; /* any uncorrected error counts */
                    have_base[i] = 1;
                }
                hbm_verdict v = hbm_guard_judge(&base[i], &now, max_temp,
                                                require_ecc);
                if (v != HBM_GUARD_OK)
                    why = hbm_verdict_text(v);
            }
            if (!why)
                continue;
            int lock = take_lock();
            if (lock < 0)
                continue; /* a boost is running and has its own checks */
            printf("%s: %s, going back to stock\n", cards[i].bdf, why);
            hbm_status s = set_card(&cards[i], cards[i].m->stock_ndiv);
            if (p)
                save_profile(uuid[i], p->ndiv, 1);
            tripped[i] = s == HBM_OK;
            close(lock);
            if (s == HBM_ERR_STRANDED)
                return 4;
        }
        for (unsigned t = 0; t < interval && !interrupted; t++)
            sleep(1);
    }
    return 0;
}

/* ---- Commands ------------------------------------------------------------ */

static int show(const char *bdf, const model *m)
{
    hbm_io io;
    uint32_t coeff;
    double mhz[HBM_PLL_COUNT];
    if (open_card(bdf, 0, &io))
        return -1;
    hbm_status s = hbm_survey(&io, &coeff);
    if (s != HBM_OK) {
        printf("%s %s: %s\n", bdf, m->name, hbm_strerror(s));
    } else {
        printf("%s %s: NDIV %u (%.1f MHz set), stock NDIV %u\n", bdf, m->name,
               hbm_ndiv(coeff), KHZ_OF(hbm_ndiv(coeff)) / 1000.0, m->stock_ndiv);
        s = hbm_meter(&io, mhz);
        if (s == HBM_OK) {
            printf("  measured MHz:");
            for (int j = 0; j < HBM_PLL_COUNT; j++)
                printf(" %.1f", mhz[j]);
            printf("\n");
        } else {
            printf("  meter: %s\n", hbm_strerror(s));
        }
    }
    close_card(&io);
    return s == HBM_OK ? 0 : -1;
}

static int status_all(void)
{
    card cards[HBM_MAX_PROFILES];
    int n = find_cards(cards, HBM_MAX_PROFILES, NULL), failed = 0;
    for (int i = 0; i < n; i++)
        if (show(cards[i].bdf, cards[i].m))
            failed = 1;
    if (!n)
        fprintf(stderr, "no Tesla V100 found\n");
    return n && !failed ? 0 : 2;
}

static void usage(void)
{
    puts("usage:\n"
         "  v100-hbm2-overclock status                         read-only, all V100 cards\n"
         "  v100-hbm2-overclock boost [--card BDF] [--to N]    find all V100, test step by step\n"
         "      up to +10% of stock, remember the result per card\n"
         "  v100-hbm2-overclock apply                          set tested clocks (for boot)\n"
         "  v100-hbm2-overclock guard                          watch ECC and temperature, go\n"
         "      back to stock on trouble\n"
         "  v100-hbm2-overclock restore --all                  every card back to stock\n"
         "  v100-hbm2-overclock step up|down --card BDF        one 13.5 MHz step\n"
         "  v100-hbm2-overclock climb --card BDF --to N --test CMD\n"
         "      step up one NDIV at a time, testing each rung; a failed rung\n"
         "      steps back to the last one that passed\n"
         "  v100-hbm2-overclock restore --card BDF             step back down to stock\n"
         "\n"
         "options:\n"
         "  --min-seconds S   repeat the test for S seconds (boost 180, climb 600)\n"
         "  --retest          boost: ignore the saved profile\n"
         "  --interval S      guard: seconds between checks (default 30)\n"
         "  --max-temp C      HBM temperature limit (default 80)\n"
         "  --no-ecc-check    run climb without ECC error counters\n"
         "  --max-ndiv N      go above +10% (71 = 958.5 MHz), up to 82. At your risk\n"
         "\n"
         "NDIV: 65=877.5 stock, 68=918, 71=958.5 (default ceiling), 78=1053, 82=1107 MHz.\n"
         "CMD must exit non-zero on any memory error; HBM_OC_BDF names the card.\n"
         "A reboot restores stock clocks.");
}

static int parse_uint(const char *s, unsigned lo, unsigned hi, unsigned *out)
{
    char *end;
    if (!s || !isdigit((unsigned char)*s))
        return -1;
    unsigned long v = strtoul(s, &end, 10);
    if (*end || v < lo || v > hi)
        return -1;
    *out = (unsigned)v;
    return 0;
}

int main(int argc, char **argv)
{
    const char *cmd = argc > 1 ? argv[1] : "";
    const char *bdf = NULL, *test = NULL, *dir = NULL;
    unsigned to = 0, max_ndiv = 0, min_seconds = 0, max_temp = 80, interval = 30;
    int require_ecc = 1, retest = 0, all = 0, i = 2;

    if (!strcmp(cmd, "status") && argc == 2)
        return status_all();
    int boost = !strcmp(cmd, "boost"), apply = !strcmp(cmd, "apply");
    int guard = !strcmp(cmd, "guard");
    if (!boost && !apply && !guard && strcmp(cmd, "step") &&
        strcmp(cmd, "climb") && strcmp(cmd, "restore")) {
        usage();
        return 2;
    }
    if (!strcmp(cmd, "step")) {
        dir = argc > 2 ? argv[2] : "";
        if (strcmp(dir, "up") && strcmp(dir, "down")) {
            usage();
            return 2;
        }
        i = 3;
    }
    for (; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        int bad = 0;
        if (!strcmp(a, "--no-ecc-check")) {
            require_ecc = 0;
            continue;
        }
        if (!strcmp(a, "--retest")) {
            retest = 1;
            continue;
        }
        if (!strcmp(a, "--all")) {
            all = 1;
            continue;
        }
        if (!v)
            bad = 1;
        else if (!strcmp(a, "--card"))
            bdf = v;
        else if (!strcmp(a, "--test"))
            test = v;
        else if (!strcmp(a, "--to"))
            bad = parse_uint(v, 60, NDIV_HARD_MAX, &to);
        else if (!strcmp(a, "--max-ndiv"))
            bad = parse_uint(v, 60, NDIV_HARD_MAX, &max_ndiv);
        else if (!strcmp(a, "--interval"))
            bad = parse_uint(v, 1, 3600, &interval);
        else if (!strcmp(a, "--min-seconds"))
            bad = parse_uint(v, 1, 86400, &min_seconds);
        else if (!strcmp(a, "--max-temp"))
            bad = parse_uint(v, 30, 90, &max_temp);
        else
            bad = 1;
        if (bad) {
            fprintf(stderr, "bad option: %s\n", a);
            return 2;
        }
        i++;
    }
    int fleet = boost || apply || guard || (all && !strcmp(cmd, "restore"));
    if (bdf && !valid_bdf(bdf)) {
        fprintf(stderr, "--card takes dddd:bb:dd.f (see v100-hbm2-overclock status)\n");
        return 2;
    }
    if (!fleet && !bdf) {
        fprintf(stderr, "--card dddd:bb:dd.f is required (see v100-hbm2-overclock status)\n");
        return 2;
    }
    if (!strcmp(cmd, "climb") && (!to || !test)) {
        fprintf(stderr, "climb needs --to and --test\n");
        return 2;
    }
    card cards[HBM_MAX_PROFILES];
    int n = find_cards(cards, HBM_MAX_PROFILES, bdf);
    if (!n) {
        fprintf(stderr, "%s\n", bdf ? "that is not a Tesla V100"
                                    : "no Tesla V100 found");
        return 2;
    }
    char self_test[640];
    if (boost && !test) {
        if (default_test(self_test, sizeof self_test)) {
            fprintf(stderr, "v100-hbm2-memtest not found next to v100-hbm2-overclock; pass --test\n");
            return 2;
        }
        test = self_test;
    }

    /* The guard takes the lock only while it changes a card. */
    if (!guard && take_lock() < 0) {
        fprintf(stderr, "cannot lock %s (not root, or already running)\n", LOCK_PATH);
        return 2;
    }

    /* No SA_RESTART: a signal only sets the flag; the climb then steps back. */
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    if (boost) {
        boost_cfg k = { test, to, max_ndiv, min_seconds ? min_seconds : 180,
                        (int)max_temp, require_ecc, retest };
        return run_boost(cards, n, &k);
    }
    if (apply)
        return run_apply(cards, n);
    if (guard)
        return run_guard(cards, n, interval, (int)max_temp, require_ecc);
    if (fleet)
        return run_restore(cards, n);

    const model *m = cards[0].m;
    unsigned ceil_ndiv = max_ndiv ? max_ndiv : hbm_default_target(m->stock_ndiv);
    if (!min_seconds)
        min_seconds = 600;
    hbm_io io;
    if (open_card(bdf, 1, &io))
        return 2;

    uint32_t coeff = 0;
    hbm_status s;
    if (!strcmp(cmd, "step")) {
        s = hbm_step(&io, !strcmp(dir, "up") ? 1 : -1, m->stock_ndiv,
                     ceil_ndiv, &coeff);
    } else if (!strcmp(cmd, "restore")) {
        s = hbm_walk(&io, m->stock_ndiv, m->stock_ndiv, NDIV_HARD_MAX);
    } else {
        check_cfg c = { bdf, test, min_seconds, (int)max_temp, require_ecc };
        unsigned good = 0;
        s = hbm_climb(&io, to, m->stock_ndiv, ceil_ndiv, check_rung, &c, &good);
        if (good)
            printf("last rung that passed: NDIV %u (%.1f MHz)\n",
                   good, KHZ_OF(good) / 1000.0);
    }
    if (s != HBM_OK)
        fprintf(stderr, "%s: %s\n", bdf, hbm_strerror(s));
    close_card(&io);
    if (s != HBM_ERR_STRANDED)
        show(bdf, m);
    return s == HBM_OK ? 0 : s == HBM_ERR_STRANDED ? 4 : 3;
}
