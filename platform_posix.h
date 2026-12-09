/* Linux side of main.c: BAR0 through sysfs, processes, locks, files.
 * Included by main.c after the card and check_cfg types. */
#ifndef PLATFORM_POSIX_H
#define PLATFORM_POSIX_H

#include <dirent.h>
#include <fcntl.h>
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

static void on_signal(int sig) { (void)sig; interrupted = 1; }

/* No SA_RESTART: a signal only sets the flag; the climb then steps back. */
static void pf_install_signals(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
}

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

static uint64_t pf_now_us(void) { return mm_now_us(NULL); }
static void pf_sleep_s(unsigned s) { sleep(s); }

/* ---- Cards --------------------------------------------------------------- */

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
    return find_model(device);
}

#ifdef HBM_OC_SIM
#define CARD_MAP_SIZE sizeof(uint32_t)
#else
#define CARD_MAP_SIZE BAR0_SIZE
#endif

static void pf_close_card(const hbm_io *io) { munmap(io->ctx, CARD_MAP_SIZE); }

#ifdef HBM_OC_SIM
#include "sim_card.h" /* test build: a fake card instead of BAR0 */
#define pf_open_card open_card
#else
static int pf_open_card(const char *bdf, int writable, hbm_io *io)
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

static int by_bdf(const void *a, const void *b)
{
    return strcmp(((const card *)a)->bdf, ((const card *)b)->bdf);
}

/* The V100 cards, in bus order. Only `only` if it is not NULL. */
static int pf_find_cards(card *out, int max, const char *only)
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

/* ---- nvidia-smi ---------------------------------------------------------- */

/* Runs `nvidia-smi -i BDF --query-gpu=QUERY --format=csv,noheader[,nounits]`. */
static FILE *pf_nvsmi_open(const char *bdf, const char *query, int nounits)
{
    char cmd[512];
    snprintf(cmd, sizeof cmd, "timeout 20 nvidia-smi -i %s --query-gpu=%s "
             "--format=csv,noheader%s", bdf, query, nounits ? ",nounits" : "");
    return popen(cmd, "r");
}

static int pf_nvsmi_close(FILE *p) { return pclose(p); }

/* ---- The memory test as a child process ---------------------------------- */

static void kill_group(pid_t pid)
{
    int status;
    kill(-pid, SIGKILL);
    while (waitpid(pid, &status, 0) < 0 && !interrupted)
        ;
}

/* Runs the test once, watching temperature while it runs. */
static int pf_run_test_once(const check_cfg *c, int *peak)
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

/* The memory test installed next to this program. */
static int pf_default_test(char *out, size_t len)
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

/* ---- Profiles and the lock ----------------------------------------------- */

static const char *pf_profile_path(void) { return PROFILE_PATH; }
static const char *pf_lock_name(void) { return LOCK_PATH; }
static void pf_make_state_dir(void) { mkdir(STATE_DIR, 0755); }
static int pf_sync(FILE *f) { return fsync(fileno(f)); }
static int pf_replace(const char *tmp, const char *path) { return rename(tmp, path); }

static int pf_take_lock(void)
{
    int fd = open(LOCK_PATH, O_CREAT | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd >= 0 && flock(fd, LOCK_EX | LOCK_NB)) {
        close(fd);
        fd = -1;
    }
    return fd;
}

static void pf_drop_lock(int lock) { close(lock); }

#endif
