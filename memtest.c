/* v100-hbm2-memtest: write/verify test of GPU memory for v100-hbm2-overclock rungs.
 * Needs only the driver's CUDA library (no CUDA Toolkit): the kernels are
 * embedded PTX that the driver compiles.
 *
 * exit 0: every word verified
 * exit 1: memory errors found
 * exit 2: the test could not run (also a failure for v100-hbm2-overclock) */
#include <ctype.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#define CUDA_LIB "nvcuda.dll"
#define CUAPI __stdcall
static void *lib_open(const char *n) { return (void *)LoadLibraryA(n); }
static void *lib_sym(void *l, const char *n)
{
    return (void *)(uintptr_t)GetProcAddress((HMODULE)l, n);
}
#else
#include <dlfcn.h>
#define CUDA_LIB "libcuda.so.1"
#define CUAPI
static void *lib_open(const char *n) { return dlopen(n, RTLD_NOW); }
static void *lib_sym(void *l, const char *n) { return dlsym(l, n); }
#endif

/* ---- the part of the CUDA driver API used here --------------------------- */

typedef int CUresult, CUdevice;
typedef uint64_t CUdeviceptr;
typedef void *CUcontext, *CUmodule, *CUfunction, *CUstream;

#define API(X) \
    X(cuInit, (unsigned)) \
    X(cuDeviceGet, (CUdevice *, int)) \
    X(cuDeviceGetByPCIBusId, (CUdevice *, const char *)) \
    X(cuDeviceGetName, (char *, int, CUdevice)) \
    X(cuCtxCreate_v2, (CUcontext *, unsigned, CUdevice)) \
    X(cuCtxDestroy_v2, (CUcontext)) \
    X(cuCtxSynchronize, (void)) \
    X(cuMemGetInfo_v2, (size_t *, size_t *)) \
    X(cuMemAlloc_v2, (CUdeviceptr *, size_t)) \
    X(cuMemsetD8_v2, (CUdeviceptr, unsigned char, size_t)) \
    X(cuMemcpyHtoD_v2, (CUdeviceptr, const void *, size_t)) \
    X(cuMemcpyDtoH_v2, (void *, CUdeviceptr, size_t)) \
    X(cuModuleLoadDataEx, (CUmodule *, const void *, unsigned, int *, void **)) \
    X(cuModuleGetFunction, (CUfunction *, CUmodule, const char *)) \
    X(cuLaunchKernel, (CUfunction, unsigned, unsigned, unsigned, unsigned, \
                       unsigned, unsigned, unsigned, CUstream, void **, void **)) \
    X(cuGetErrorString, (CUresult, const char **))

#define DECLARE(name, args) static CUresult (CUAPI *name) args;
API(DECLARE)

static int load_cuda(void)
{
    void *lib = lib_open(CUDA_LIB);
    if (!lib) {
        fprintf(stderr, "cannot load " CUDA_LIB "\n");
        return -1;
    }
#define LOAD(name, args) \
    *(void **)&name = lib_sym(lib, #name); \
    if (!name) { fprintf(stderr, "missing symbol " #name "\n"); return -1; }
    API(LOAD)
    return 0;
}

static void die(CUresult r, const char *what)
{
    const char *msg = "?";
    cuGetErrorString(r, &msg);
    fprintf(stderr, "%s failed: %s (%d)\n", what, msg, r);
    exit(2);
}
#define CU(call) do { CUresult r_ = call; if (r_) die(r_, #call); } while (0)

/* ---- kernels ------------------------------------------------------------- */

/* Value of the 64-bit word with global index g:
 *   v = (hashed ? splitmix(g + base) : base) ^ flip
 * fill  writes v.
 * check compares with v; if rewrite, then stores ~v. Errors are counted in
 * res[0]; the first one is recorded as index, expected, read. */
#define VALUE(reg_g, label) \
    "  mov.u64 %rd5, %rd3;\n"                      /* base */ \
    "  setp.eq.u32 %p1, %r5, 0;\n" \
    "  @%p1 bra " label ";\n" \
    "  add.u64 %rd5, " reg_g ", %rd3;\n" \
    "  mul.lo.u64 %rd5, %rd5, 0x9E3779B97F4A7C15;\n" \
    "  shr.u64 %rd6, %rd5, 30;\n" \
    "  xor.b64 %rd5, %rd5, %rd6;\n" \
    "  mul.lo.u64 %rd5, %rd5, 0xBF58476D1CE4E5B9;\n" \
    "  shr.u64 %rd6, %rd5, 27;\n" \
    "  xor.b64 %rd5, %rd5, %rd6;\n" \
    "  mul.lo.u64 %rd5, %rd5, 0x94D049BB133111EB;\n" \
    "  shr.u64 %rd6, %rd5, 31;\n" \
    "  xor.b64 %rd5, %rd5, %rd6;\n" \
    label ":\n" \
    "  xor.b64 %rd5, %rd5, %rd4;\n"

/* Thread index -> %rd7 (local word), %rd8 (global word), %rd9 (address). */
#define INDEX(kernel) \
    "  mov.u32 %r1, %ctaid.x;\n" \
    "  mov.u32 %r2, %ntid.x;\n" \
    "  mov.u32 %r3, %tid.x;\n" \
    "  mul.wide.u32 %rd7, %r1, %r2;\n" \
    "  cvt.u64.u32 %rd8, %r3;\n" \
    "  add.u64 %rd7, %rd7, %rd8;\n" \
    "  setp.ge.u64 %p0, %rd7, %rd1;\n" \
    "  @%p0 bra " kernel "_end;\n" \
    "  add.u64 %rd8, %rd7, %rd2;\n" \
    "  shl.b64 %rd9, %rd7, 3;\n" \
    "  add.u64 %rd9, %rd0, %rd9;\n"

#define LOAD_PARAMS(k) \
    "  .reg .pred %p<6>;\n" \
    "  .reg .b32 %r<8>;\n" \
    "  .reg .b64 %rd<16>;\n" \
    "  ld.param.u64 %rd0, [" k "_ptr];\n" \
    "  ld.param.u64 %rd1, [" k "_n];\n" \
    "  ld.param.u64 %rd2, [" k "_first];\n" \
    "  ld.param.u64 %rd3, [" k "_base];\n" \
    "  ld.param.u64 %rd4, [" k "_flip];\n" \
    "  ld.param.u32 %r5, [" k "_hashed];\n"

#define PARAMS(k) \
    ".param .u64 " k "_ptr, .param .u64 " k "_n, .param .u64 " k "_first,\n" \
    " .param .u64 " k "_base, .param .u64 " k "_flip, .param .u32 " k "_hashed"

static const char PTX[] =
    ".version 6.0\n.target sm_60\n.address_size 64\n"
    ".visible .entry fill(" PARAMS("fill") ")\n{\n"
    LOAD_PARAMS("fill")
    INDEX("fill")
    VALUE("%rd8", "fill_value")
    "  st.global.u64 [%rd9], %rd5;\n"
    "fill_end:\n  ret;\n}\n"
    ".visible .entry check(" PARAMS("check") ",\n"
    " .param .u32 check_rewrite, .param .u64 check_res)\n{\n"
    LOAD_PARAMS("check")
    "  ld.param.u32 %r6, [check_rewrite];\n"
    "  ld.param.u64 %rd10, [check_res];\n"
    INDEX("check")
    VALUE("%rd8", "check_value")
    "  ld.volatile.global.u64 %rd11, [%rd9];\n"
    "  setp.eq.u64 %p2, %rd11, %rd5;\n"
    "  @%p2 bra check_ok;\n"
    "  atom.global.add.u64 %rd12, [%rd10], 1;\n"
    "  setp.ne.u64 %p3, %rd12, 0;\n"
    "  @%p3 bra check_ok;\n"
    "  st.global.u64 [%rd10+8], %rd8;\n"
    "  st.global.u64 [%rd10+16], %rd5;\n"
    "  st.global.u64 [%rd10+24], %rd11;\n"
    "check_ok:\n"
    "  setp.eq.u32 %p4, %r6, 0;\n"
    "  @%p4 bra check_end;\n"
    "  not.b64 %rd13, %rd5;\n"
    "  st.global.u64 [%rd9], %rd13;\n"
    "check_end:\n  ret;\n}\n";

/* ---- test ---------------------------------------------------------------- */

#define BLOCK 256u
#define CHUNK_BYTES ((size_t)256 << 20)
#define MIN_CHUNK ((size_t)4 << 20)
#define MAX_CHUNKS 1024

typedef struct { CUdeviceptr ptr; uint64_t words, first; } chunk;

static chunk chunks[MAX_CHUNKS];
static int nchunks;
static CUfunction fill_fn, check_fn;
static CUdeviceptr result;

static void launch(CUfunction f, uint64_t words, void **params)
{
    unsigned grid = (unsigned)((words + BLOCK - 1) / BLOCK);
    CU(cuLaunchKernel(f, grid, 1, 1, BLOCK, 1, 1, 0, NULL, params, NULL));
    CU(cuCtxSynchronize());
}

static void fill_all(uint64_t base, uint64_t flip, uint32_t hashed)
{
    for (int i = 0; i < nchunks; i++) {
        chunk *c = &chunks[i];
        void *p[] = { &c->ptr, &c->words, &c->first, &base, &flip, &hashed };
        launch(fill_fn, c->words, p);
    }
}

static void check_all(uint64_t base, uint64_t flip, uint32_t hashed,
                      uint32_t rewrite)
{
    for (int i = 0; i < nchunks; i++) {
        chunk *c = &chunks[i];
        void *p[] = { &c->ptr, &c->words, &c->first, &base, &flip, &hashed,
                      &rewrite, &result };
        launch(check_fn, c->words, p);
    }
}

/* Returns the number of bad words seen by this round. Every chunk is written
 * before any is read, so reads come from DRAM and not from the L2 cache. */
static uint64_t run_round(const char *name, uint64_t base, uint32_t hashed,
                          int inject)
{
    uint64_t res[4];
    CU(cuMemsetD8_v2(result, 0, sizeof res));
    fill_all(base, 0, hashed);
    if (inject) {
        /* Self-test: corrupt one word of the last chunk behind the test. */
        chunk *c = &chunks[nchunks - 1];
        CUdeviceptr at = c->ptr + (c->words / 2) * 8;
        uint64_t v;
        CU(cuMemcpyDtoH_v2(&v, at, 8));
        v ^= 1ull << 17;
        CU(cuMemcpyHtoD_v2(at, &v, 8));
    }
    check_all(base, 0, hashed, 1);          /* verify v, write ~v */
    check_all(base, ~0ull, hashed, 1);      /* verify ~v, write v */
    check_all(base, 0, hashed, 0);          /* verify v again */
    CU(cuMemcpyDtoH_v2(res, result, sizeof res));
    if (res[0]) {
        printf("%s: %" PRIu64 " bad words; first at word %" PRIu64
               ": expected %016" PRIx64 " read %016" PRIx64
               " differing bits %016" PRIx64 "\n",
               name, res[0], res[1], res[2], res[3], res[2] ^ res[3]);
    }
    return res[0];
}

static size_t allocate(size_t want)
{
    size_t total = 0, size = CHUNK_BYTES;
    uint64_t first = 0;
    while (total < want && nchunks < MAX_CHUNKS && size >= MIN_CHUNK) {
        size_t ask = want - total < size ? want - total : size;
        ask &= ~(size_t)7;
        CUdeviceptr p;
        if (ask < MIN_CHUNK)
            break;
        if (cuMemAlloc_v2(&p, ask) != 0) {
            size /= 2;
            continue;
        }
        chunks[nchunks++] = (chunk){ p, ask / 8, first };
        first += ask / 8;
        total += ask;
    }
    return total;
}

static int parse_num(const char *s, unsigned long max, unsigned long *out)
{
    char *end;
    if (!s || !isdigit((unsigned char)*s))
        return -1;
    *out = strtoul(s, &end, 10);
    return *end || *out > max ? -1 : 0;
}

static void usage(void)
{
    puts("usage: v100-hbm2-memtest [--pci dddd:bb:dd.f | --device N] [options]\n"
         "  --pci BDF       card to test (default: $HBM_OC_BDF, else device 0)\n"
         "  --mb N          test N MiB (default: all free memory minus reserve)\n"
         "  --reserve-mb N  memory left free (default 512)\n"
         "  --passes N      full passes (default 1)\n"
         "  --inject-error  self-test: corrupt one word, must exit 1\n"
         "exit: 0 clean, 1 memory errors, 2 could not run");
}

int main(int argc, char **argv)
{
    const char *pci = getenv("HBM_OC_BDF");
    unsigned long device = 0, mb = 0, reserve_mb = 512, passes = 1;
    int inject = 0, use_index = 0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        int bad = 0;
        if (!strcmp(a, "--inject-error")) {
            inject = 1;
            continue;
        }
        if (!strcmp(a, "--pci") && v)
            pci = v;
        else if (!strcmp(a, "--device"))
            bad = parse_num(v, 63, &device), use_index = 1;
        else if (!strcmp(a, "--mb"))
            bad = parse_num(v, 1 << 20, &mb) || mb < 4;
        else if (!strcmp(a, "--reserve-mb"))
            bad = parse_num(v, 1 << 20, &reserve_mb);
        else if (!strcmp(a, "--passes"))
            bad = parse_num(v, 1000000, &passes) || passes < 1;
        else
            bad = 1;
        if (bad) {
            usage();
            return 2;
        }
        i++;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (load_cuda())
        return 2;
    CU(cuInit(0));

    CUdevice dev;
    char name[128] = "";
    if (pci && *pci && !use_index)
        CU(cuDeviceGetByPCIBusId(&dev, pci));
    else
        CU(cuDeviceGet(&dev, (int)device));
    CU(cuDeviceGetName(name, sizeof name, dev));

    CUcontext ctx;
    CU(cuCtxCreate_v2(&ctx, 0, dev));
    CUmodule mod;
    static char log[8192];
    int options[] = { 5 /* error log */, 6 /* its size */ };
    void *values[] = { log, (void *)(uintptr_t)sizeof log };
    CUresult r = cuModuleLoadDataEx(&mod, PTX, 2, options, values);
    if (r) {
        fprintf(stderr, "%s\n", log);
        die(r, "cuModuleLoadDataEx");
    }
    CU(cuModuleGetFunction(&fill_fn, mod, "fill"));
    CU(cuModuleGetFunction(&check_fn, mod, "check"));
    CU(cuMemAlloc_v2(&result, 32));

    size_t free_b, total_b;
    CU(cuMemGetInfo_v2(&free_b, &total_b));
    size_t reserve = (size_t)reserve_mb << 20;
    size_t want = mb ? (size_t)mb << 20 : free_b > reserve ? free_b - reserve : 0;
    size_t got = allocate(want);
    /* A test of a small part of what was asked for proves little. */
    if (!got || got < want / 10 * 9) {
        fprintf(stderr, "could allocate only %zu of %zu MiB\n",
                got >> 20, want >> 20);
        return 2;
    }
    printf("%s: testing %zu of %zu MiB in %d chunks\n",
           name, got >> 20, total_b >> 20, nchunks);

    static const struct { const char *name; uint64_t value; } patterns[] = {
        { "zeros/ones",    0x0000000000000000ull },
        { "checkerboard",  0x5555555555555555ull },
        { "word toggle",   0x00000000ffffffffull },
        { "byte toggle",   0x00ff00ff00ff00ffull },
        { "nibbles",       0x0f0f0f0f0f0f0f0full },
    };
    uint64_t errors = 0;
    /* New hashed data on every run, since v100-hbm2-overclock repeats the test. */
    uint64_t seed = (uint64_t)time(NULL);
    printf("seed %" PRIu64 "\n", seed);
    for (unsigned long pass = 0; pass < passes && !errors; pass++) {
        for (size_t i = 0; i < sizeof patterns / sizeof *patterns && !errors; i++) {
            errors = run_round(patterns[i].name, patterns[i].value, 0, inject);
            inject = 0;
        }
        /* Unique value per word: also catches addressing errors. */
        for (int k = 0; k < 3 && !errors; k++)
            errors = run_round("hashed address",
                               (seed + pass * 3 + k) * 0x9E3779B97F4A7C15ull, 1, 0);
        if (!errors)
            printf("pass %lu of %lu clean\n", pass + 1, passes);
    }
    cuCtxDestroy_v2(ctx);              /* also frees the allocations */
    printf(errors ? "FAIL\n" : "OK\n");
    return errors ? 1 : 0;
}
