/* Windows platform layer test (build: gcc -std=gnu11 -Wno-unused-function -I.. -o test_win.exe test_win.c ../hbm_core.c ../hbm_fleet.c -ladvapi32).
 * Set ProgramData to a scratch folder holding v100-hbm2-overclock first. */
#include "hbm_core.h"
#include "hbm_fleet.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static volatile sig_atomic_t interrupted;
typedef struct { unsigned id; const char *name; unsigned stock_ndiv; } model;
typedef struct { char bdf[16]; const model *m; } card;
typedef struct { const char *bdf, *test; unsigned min_seconds; int max_temp, require_ecc; } check_cfg;
static int g_temp = 40;
static int read_health(const char *bdf, hbm_health *h) { (void)bdf; memset(h, 0, sizeof *h); h->temp = g_temp; return 0; }
static const model *find_model(unsigned d) { (void)d; return NULL; }
#include "../platform_win.h"
#define CHECK(c) do { int ok_ = !!(c); printf("%s %s\n", ok_ ? "ok  " : "FAIL", #c); if (!ok_) bad++; } while (0)
int main(int argc, char **argv)
{
    int bad = 0, peak = 0;
    if (argc > 1) { /* second process: the lock must be refused */
        CHECK(pf_take_lock() < 0);
        return bad;
    }
    check_cfg c = { "0000:03:00.0", "exit 0", 1, 80, 1 };
    CHECK(pf_run_test_once(&c, &peak) == 0);
    c.test = "exit 3";
    CHECK(pf_run_test_once(&c, &peak) == -1);
    c.test = "echo %HBM_OC_BDF%| findstr 0000:03:00.0 >nul";
    CHECK(pf_run_test_once(&c, &peak) == 0);
    peak = 0; c.test = "ping -n 4 127.0.0.1 >nul";
    uint64_t t0 = pf_now_us();
    CHECK(pf_run_test_once(&c, &peak) == 0 && pf_now_us() - t0 > 2500000);
    CHECK(peak == 40);
    g_temp = 90; c.test = "ping -n 30 127.0.0.1 >nul"; t0 = pf_now_us();
    CHECK(pf_run_test_once(&c, &peak) == -1 && pf_now_us() - t0 < 5000000);
    g_temp = 40;
    /* the killed test must leave no ping behind */
    Sleep(500);
    FILE *p = _popen("tasklist /fi \"imagename eq ping.exe\" /nh", "r"); char l[200]; int left = 0;
    while (fgets(l, sizeof l, p)) if (strstr(l, "ping.exe")) left++;
    _pclose(p);
    CHECK(left == 0);
    /* profiles */
    pf_make_state_dir();
    char tmp[300]; snprintf(tmp, sizeof tmp, "%s.tmp", pf_profile_path());
    FILE *f = fopen(tmp, "w"); CHECK(f != NULL);
    if (f) { fputs("GPU-x 71 ok\n", f); CHECK(!fflush(f) && !pf_sync(f)); fclose(f); CHECK(pf_replace(tmp, pf_profile_path()) == 0); }
    f = fopen(tmp, "w"); fputs("GPU-x 70 ok\n", f); fclose(f);
    CHECK(pf_replace(tmp, pf_profile_path()) == 0);
    f = fopen(pf_profile_path(), "r"); char line[64] = ""; if (f) { fgets(line, sizeof line, f); fclose(f); }
    CHECK(!strcmp(line, "GPU-x 70 ok\n"));
    printf("profile path %s\n", pf_profile_path());
    /* lock */
    CHECK(pf_take_lock() >= 0);
    char cmd[400]; snprintf(cmd, sizeof cmd, "\"%s\" second", argv[0]);
    CHECK(system(cmd) == 0);
    pf_drop_lock(1);
    CHECK(pf_take_lock() >= 0);
    pf_drop_lock(1);
    return bad;
}
