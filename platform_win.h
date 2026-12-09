/* Windows side of main.c. BAR0 is reached through the PawnIO driver and the
 * small module windows/NvidiaV100Hbm.p; nothing else touches the card.
 * Included by main.c after the card and check_cfg types. */
#ifndef PLATFORM_WIN_H
#define PLATFORM_WIN_H

#include <io.h>
#include <windows.h>
#include <sddl.h>

#define MODULE_NAME "NvidiaV100Hbm.bin"
#define LOCK_NAME "Global\\v100-hbm2-overclock"

/* ---- Signals, time ------------------------------------------------------- */

static BOOL WINAPI on_ctrl(DWORD type)
{
    (void)type;
    interrupted = 1;
    return TRUE;
}

static void pf_install_signals(void) { SetConsoleCtrlHandler(on_ctrl, TRUE); }

static uint64_t pf_now_us(void)
{
    static LARGE_INTEGER freq;
    LARGE_INTEGER t;
    if (!freq.QuadPart)
        QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t);
    return (uint64_t)(t.QuadPart / freq.QuadPart) * 1000000u +
           (uint64_t)(t.QuadPart % freq.QuadPart) * 1000000u / (uint64_t)freq.QuadPart;
}

static void pf_sleep_s(unsigned s) { Sleep(s * 1000u); }

static uint64_t io_now_us(void *ctx) { (void)ctx; return pf_now_us(); }

static void io_sleep_us(void *ctx, uint32_t us)
{
    (void)ctx;
    uint64_t end = pf_now_us() + us;
    if (us >= 2000)
        Sleep((us - 1000) / 1000);
    while (pf_now_us() < end)
        Sleep(0);
}

/* ---- Registers through PawnIO -------------------------------------------- */

typedef HRESULT (WINAPI *pio_open_fn)(PHANDLE);
typedef HRESULT (WINAPI *pio_load_fn)(HANDLE, const UCHAR *, SIZE_T);
typedef HRESULT (WINAPI *pio_exec_fn)(HANDLE, PCSTR, const ULONG64 *, SIZE_T,
                                      PULONG64, SIZE_T, PSIZE_T);
typedef HRESULT (WINAPI *pio_close_fn)(HANDLE);

typedef struct {
    HMODULE lib;
    HANDLE h;
    pio_exec_fn exec;
    pio_close_fn close;
    ULONG64 bus, dev, fn;
} pio_card;

static int pio_call(pio_card *c, const char *name, const ULONG64 *in,
                    SIZE_T in_n, ULONG64 *out, SIZE_T out_n)
{
    SIZE_T got = 0;
    HRESULT hr = c->exec(c->h, name, in, in_n, out, out_n, &got);
    if (FAILED(hr)) {
        static int shown;
        if (!shown++)
            fprintf(stderr, "PawnIO %s failed: 0x%08lx\n", name, (unsigned long)hr);
        return -1;
    }
    return 0;
}

static uint32_t io_read32(void *ctx, uint32_t off)
{
    pio_card *c = ctx;
    ULONG64 in[4] = { c->bus, c->dev, c->fn, off }, out[1] = { 0 };
    if (pio_call(c, "ioctl_read_register", in, 4, out, 1))
        return 0xffffffffu;
    return (uint32_t)out[0];
}

/* A write the module refuses is seen by the caller as a failed readback. */
static void io_write32(void *ctx, uint32_t off, uint32_t val)
{
    pio_card *c = ctx;
    ULONG64 in[4] = { c->bus, c->dev, c->fn, val }, out[1] = { 0 };
    if (off != PLL_COEFF_MC) {
        fprintf(stderr, "refusing to write register 0x%06x\n", off);
        return;
    }
    pio_call(c, "ioctl_set_hbm_coefficient", in, 4, out, 1);
}

static int self_dir(char *out, size_t len)
{
    DWORD n = GetModuleFileNameA(NULL, out, (DWORD)len);
    if (!n || n >= len)
        return -1;
    char *slash = strrchr(out, '\\');
    if (!slash)
        return -1;
    slash[1] = 0;
    return 0;
}

static int read_all(const char *path, UCHAR **data, SIZE_T *size)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0 || n > (1 << 20)) {
        fclose(f);
        return -1;
    }
    *data = malloc((size_t)n);
    if (!*data || fread(*data, 1, (size_t)n, f) != (size_t)n) {
        free(*data);
        fclose(f);
        return -1;
    }
    fclose(f);
    *size = (SIZE_T)n;
    return 0;
}

/* PawnIO is installed to %ProgramFiles%\PawnIO; the installer cannot change it. */
static HMODULE load_pawnio(void)
{
    char path[MAX_PATH];
    const char *pf = getenv("ProgramFiles");
    snprintf(path, sizeof path, "%s\\PawnIO\\PawnIOLib.dll", pf ? pf : "C:\\Program Files");
    return LoadLibraryA(path);
}

static int parse_bdf(const char *bdf, unsigned *bus, unsigned *dev, unsigned *fn)
{
    unsigned dom;
    return sscanf(bdf, "%x:%x:%x.%x", &dom, bus, dev, fn) == 4 && dom == 0 ? 0 : -1;
}

static void pf_close_card(const hbm_io *io)
{
    pio_card *c = io->ctx;
    if (c->h)
        c->close(c->h);
    if (c->lib)
        FreeLibrary(c->lib);
    free(c);
}

static int pf_open_card(const char *bdf, int writable, hbm_io *io)
{
    (void)writable;
    unsigned bus, dev, fn;
    char dir[MAX_PATH], path[MAX_PATH + 40];
    UCHAR *blob = NULL;
    SIZE_T blob_size = 0;
    pio_card *c = calloc(1, sizeof *c);
    if (!c)
        return -1;
    if (parse_bdf(bdf, &bus, &dev, &fn)) {
        fprintf(stderr, "%s: PCI domain must be 0000 on Windows\n", bdf);
        goto fail;
    }
    c->bus = bus, c->dev = dev, c->fn = fn;
    c->lib = load_pawnio();
    if (!c->lib) {
        fprintf(stderr, "PawnIO is not installed (https://pawnio.eu)\n");
        goto fail;
    }
    pio_open_fn open_fn = (pio_open_fn)(void *)GetProcAddress(c->lib, "pawnio_open");
    pio_load_fn load_fn = (pio_load_fn)(void *)GetProcAddress(c->lib, "pawnio_load");
    c->exec = (pio_exec_fn)(void *)GetProcAddress(c->lib, "pawnio_execute");
    c->close = (pio_close_fn)(void *)GetProcAddress(c->lib, "pawnio_close");
    if (!open_fn || !load_fn || !c->exec || !c->close) {
        fprintf(stderr, "PawnIOLib.dll is too old\n");
        goto fail;
    }
    const char *override = getenv("V100_HBM_MODULE");
    if (override) {
        snprintf(path, sizeof path, "%s", override);
    } else if (self_dir(dir, sizeof dir) == 0) {
        snprintf(path, sizeof path, "%s%s", dir, MODULE_NAME);
    } else {
        goto fail;
    }
    if (read_all(path, &blob, &blob_size)) {
        fprintf(stderr, "cannot read the PawnIO module %s\n", path);
        goto fail;
    }
    HRESULT hr = open_fn(&c->h);
    if (FAILED(hr)) {
        c->h = NULL;
        fprintf(stderr, "cannot open PawnIO (run as administrator): 0x%08lx\n",
                (unsigned long)hr);
        goto fail;
    }
    hr = load_fn(c->h, blob, blob_size);
    free(blob);
    blob = NULL;
    if (FAILED(hr)) {
        fprintf(stderr, "PawnIO refused the module: 0x%08lx (an unsigned module "
                "needs the PawnIO unrestricted edition)\n", (unsigned long)hr);
        goto fail;
    }
    *io = (hbm_io){ c, io_read32, io_write32, io_now_us, io_sleep_us };
    return 0;
fail:
    free(blob);
    hbm_io dead = { c, NULL, NULL, NULL, NULL };
    pf_close_card(&dead);
    return -1;
}

/* ---- nvidia-smi ---------------------------------------------------------- */

/* nvidia-smi on Windows names the card 00000000:bb:dd.f. */
static FILE *pf_nvsmi_open(const char *bdf, const char *query, int nounits)
{
    char cmd[512];
    snprintf(cmd, sizeof cmd, "nvidia-smi -i 0000%s --query-gpu=%s "
             "--format=csv,noheader%s", bdf, query, nounits ? ",nounits" : "");
    return _popen(cmd, "r");
}

static int pf_nvsmi_close(FILE *p) { return _pclose(p); }

static int by_bdf(const void *a, const void *b)
{
    return strcmp(((const card *)a)->bdf, ((const card *)b)->bdf);
}

/* The V100 cards, in bus order, as listed by nvidia-smi. */
static int pf_find_cards(card *out, int max, const char *only)
{
    FILE *p = _popen("nvidia-smi --query-gpu=pci.bus_id,pci.device_id "
                     "--format=csv,noheader", "r");
    if (!p) {
        fprintf(stderr, "cannot run nvidia-smi\n");
        return 0;
    }
    char line[256];
    int n = 0;
    while (fgets(line, sizeof line, p) && n < max) {
        unsigned dom, bus, dev, fn;
        unsigned long ids;
        if (sscanf(line, " %x:%x:%x.%x, 0x%lx", &dom, &bus, &dev, &fn, &ids) != 5 ||
            dom != 0)
            continue;
        const model *m = find_model((unsigned)(ids >> 16));
        char bdf[16];
        snprintf(bdf, sizeof bdf, "0000:%02x:%02x.%x", bus, dev, fn);
        if (!m || (only && _stricmp(only, bdf)))
            continue;
        memcpy(out[n].bdf, bdf, 13);
        out[n].bdf[12] = 0;
        out[n++].m = m;
    }
    _pclose(p);
    qsort(out, (size_t)n, sizeof *out, by_bdf);
    return n;
}

/* ---- The memory test as a child process ---------------------------------- */

static int pf_run_test_once(const check_cfg *c, int *peak)
{
    SetEnvironmentVariableA("HBM_OC_BDF", c->bdf);
    char cmd[1200];
    snprintf(cmd, sizeof cmd, "cmd.exe /d /s /c \"%s\"", c->test);
    HANDLE job = CreateJobObjectA(NULL, NULL);
    if (!job)
        return -1;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION lim;
    memset(&lim, 0, sizeof lim);
    lim.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &lim, sizeof lim);
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_SUSPENDED, NULL, NULL,
                        &si, &pi)) {
        CloseHandle(job);
        return -1;
    }
    AssignProcessToJobObject(job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    int result = -1;
    for (unsigned tick = 0;; tick++) {
        DWORD w = WaitForSingleObject(pi.hProcess, 200);
        if (w == WAIT_OBJECT_0) {
            DWORD code = 1;
            GetExitCodeProcess(pi.hProcess, &code);
            result = code == 0 ? 0 : -1;
            break;
        }
        if (interrupted)
            break;
        if (tick % 10 == 0) {
            hbm_health h;
            if (read_health(c->bdf, &h)) {
                printf("  cannot read temperature, stopping the test\n");
                break;
            }
            if (h.temp > *peak)
                *peak = h.temp;
            if (h.temp > c->max_temp) {
                printf("  HBM %d C is above the %d C limit\n", h.temp, c->max_temp);
                break;
            }
        }
    }
    TerminateJobObject(job, 1); /* also ends the memory test's children */
    CloseHandle(pi.hProcess);
    CloseHandle(job);
    return result;
}

/* The memory test installed next to this program. */
static int pf_default_test(char *out, size_t len)
{
    char dir[MAX_PATH], path[MAX_PATH + 40];
    if (self_dir(dir, sizeof dir) || strchr(dir, '"'))
        return -1;
    snprintf(path, sizeof path, "%sv100-hbm2-memtest.exe", dir);
    if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES)
        return -1;
    int w = snprintf(out, len, "\"%s\"", path);
    return w > 0 && (size_t)w < len ? 0 : -1;
}

/* ---- Profiles and the lock ----------------------------------------------- */

static char g_state_dir[MAX_PATH], g_profile_path[MAX_PATH + 16];

static const char *pf_profile_path(void)
{
    if (!g_profile_path[0]) {
        const char *pd = getenv("ProgramData");
        snprintf(g_state_dir, sizeof g_state_dir, "%s\\v100-hbm2-overclock",
                 pd ? pd : "C:\\ProgramData");
        snprintf(g_profile_path, sizeof g_profile_path, "%s\\profiles", g_state_dir);
    }
    return g_profile_path;
}

static const char *pf_lock_name(void) { return LOCK_NAME; }

/* Only SYSTEM and administrators may change the profiles. */
static void pf_make_state_dir(void)
{
    pf_profile_path();
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, FALSE };
    if (ConvertStringSecurityDescriptorToSecurityDescriptorA(
            "D:P(A;OICI;GA;;;SY)(A;OICI;GA;;;BA)", SDDL_REVISION_1,
            &sa.lpSecurityDescriptor, NULL)) {
        CreateDirectoryA(g_state_dir, &sa);
        LocalFree(sa.lpSecurityDescriptor);
    }
}

static int pf_sync(FILE *f) { return _commit(_fileno(f)); }

static int pf_replace(const char *tmp, const char *path)
{
    return MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)
               ? 0 : -1;
}

static HANDLE g_lock;

static int pf_take_lock(void)
{
    g_lock = CreateMutexA(NULL, FALSE, LOCK_NAME);
    if (!g_lock)
        return -1;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(g_lock);
        g_lock = NULL;
        return -1;
    }
    return 1;
}

static void pf_drop_lock(int lock)
{
    (void)lock;
    if (g_lock)
        CloseHandle(g_lock);
    g_lock = NULL;
}

#endif
