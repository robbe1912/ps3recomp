/*
 * ps3recomp - cellFs on a file larger than 4 GiB (ppu_fs.cpp).
 *
 * Windows is LLP64: `long` is 32 bits, so a file past 2 GiB needs 64-bit
 * seek/tell/stat calls. This fixture creates a sparse 5 GiB file with a
 * marker near its end, then drives cellFsStat, cellFsOpen, cellFsLseek,
 * cellFsRead and cellFsFstat through ppu_fs.cpp and checks every size and
 * offset comes back whole. On an LP64 host it passes either way; build it
 * for Windows (MSVC, MinGW-w64 or llvm-mingw) to exercise the LLP64 path.
 *
 *   tools/test_ppu_fs_large_file.py [--exe-out PATH]
 *   test_fs_large_file [DIR]     (DIR: where the sparse file goes; default
 *                                 the system temp directory)
 */
#include "ppu_fs.cpp"
#ifdef _WIN32
#  include <windows.h>
#  include <winioctl.h>
#  include <dbghelp.h>
#  include <csignal>
#  include <exception>
#endif

#ifdef _WIN32
/* ---- crash report: a failure on a CI runner must name its site ---- */
static void crash_address(const char* what, DWORD64 addr)
{
    HMODULE mod = NULL; char path[MAX_PATH] = "?"; DWORD64 base = 0;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)(uintptr_t)addr, &mod)) {
        base = (DWORD64)(uintptr_t)mod;
        if (!GetModuleFileNameA(mod, path, sizeof path)) strcpy(path, "?");
    }
    fprintf(stderr, "[crash] %-5s 0x%016llX %s+0x%llX\n", what, (unsigned long long)addr, path,
            (unsigned long long)(addr - base));
}

/* DIAG (temporary): nearest export of one frame, where dbghelp has one. */
static void crash_symbol(DWORD64 addr)
{
    char buffer[sizeof(SYMBOL_INFO) + 512]; SYMBOL_INFO* si = (SYMBOL_INFO*)buffer;
    memset(si, 0, sizeof buffer); si->SizeOfStruct = sizeof(SYMBOL_INFO); si->MaxNameLen = 511;
    DWORD64 disp = 0;
    if (SymFromAddr(GetCurrentProcess(), addr, &disp, si))
        fprintf(stderr, "[crash]        in %s+0x%llx\n", si->Name, (unsigned long long)disp);
}

static LONG WINAPI crash_report(EXCEPTION_POINTERS* ep)
{
    EXCEPTION_RECORD* er = ep->ExceptionRecord;
    fprintf(stderr, "[crash] exception 0x%08lX\n", (unsigned long)er->ExceptionCode);
    crash_address("at", (DWORD64)(uintptr_t)er->ExceptionAddress);
    if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2)
        fprintf(stderr, "[crash] %s 0x%016llX\n", er->ExceptionInformation[0] ? "write to" : "read from",
                (unsigned long long)er->ExceptionInformation[1]);
#  ifdef _M_X64
    HANDLE proc = GetCurrentProcess();
    if (SymInitialize(proc, NULL, TRUE)) {
        CONTEXT ctx = *ep->ContextRecord;
        STACKFRAME64 sf; memset(&sf, 0, sizeof sf);
        sf.AddrPC.Mode = sf.AddrStack.Mode = sf.AddrFrame.Mode = AddrModeFlat;
        sf.AddrPC.Offset = ctx.Rip; sf.AddrStack.Offset = ctx.Rsp; sf.AddrFrame.Offset = ctx.Rbp;
        for (int i = 0; i < 32; i++) {
            if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, proc, GetCurrentThread(), &sf, &ctx, NULL,
                             SymFunctionTableAccess64, SymGetModuleBase64, NULL) || !sf.AddrPC.Offset) break;
            crash_address("frame", sf.AddrPC.Offset);
            crash_symbol(sf.AddrPC.Offset);
        }
        SymCleanup(proc);
    }
#  endif
    fflush(stderr);
    return EXCEPTION_EXECUTE_HANDLER;
}

static void crash_invalid_parameter(const wchar_t* expr, const wchar_t* func,
                                    const wchar_t* file, unsigned line, uintptr_t)
{
    char e[128] = "", f[128] = "", p[MAX_PATH] = "";
    for (int i = 0; i < 127 && expr && expr[i]; i++) e[i] = (char)expr[i];
    for (int i = 0; i < 127 && func && func[i]; i++) f[i] = (char)func[i];
    for (int i = 0; i < MAX_PATH - 1 && file && file[i]; i++) p[i] = (char)file[i];
    fprintf(stderr, "[crash] invalid parameter: %s in %s (%s:%u)\n", e, f, p, line);
    fflush(stderr);
}

static void crash_signal(int sig)
{
    fprintf(stderr, "[crash] signal %d\n", sig);
    fflush(stderr);
    _exit(128 + sig);
}

/* An uncaught exception ends in std::terminate, which calls abort(). */
static void crash_terminate()
{
    fprintf(stderr, "[crash] terminate called\n");
    fflush(stderr);
}
#endif

/* ---- link stubs: nothing on the paths this test drives calls them ---- */
extern "C" {
uint8_t* vm_base = nullptr;
uint32_t ppu_vm_size = 0;
void vm_write32(uint64_t a, uint32_t v) { uint32_t be = __builtin_bswap32(v); memcpy(vm_base + a, &be, 4); }
void vm_write64(uint64_t a, uint64_t v) { uint64_t be = __builtin_bswap64(v); memcpy(vm_base + a, &be, 8); }
void ppu_guest_caller(char* out, size_t n) { if (n) out[0] = 0; }
void ps3_vfs_ps3game_fallback(char* path, size_t cap) { (void)path; (void)cap; }
void ydkj_host_bt(const char* tag) { (void)tag; }
void ps3_hle_register_ctx(uint32_t, const char*, void (*)(ppu_context*)) {}
}
ps3_guest_caller_fn g_ps3_guest_caller = nullptr;
const char* edat_resolve(const char* host_path, char* buf, size_t cap) { (void)buf; (void)cap; return host_path; }

static uint32_t rd32(uint32_t a) { uint32_t v; memcpy(&v, vm_base + a, 4); return __builtin_bswap32(v); }
static uint64_t rd64(uint32_t a) { uint64_t v; memcpy(&v, vm_base + a, 8); return __builtin_bswap64(v); }

static int fails = 0;
#define CHECK(c, ...) do { printf((c) ? "[PASS] " : "[FAIL] "); printf(__VA_ARGS__); printf("\n"); \
                           if (!(c)) fails++; } while (0)

static const uint64_t FILE_SIZE = (5ULL << 30) + 16;   /* past 2 GiB and past 4 GiB */
static const uint64_t MARK_OFF  = (5ULL << 30) + 8;

/* The fixture's own file setup uses 64-bit calls directly, independent of the
 * code under test. Returns 0 when the sparse file is ready. */
static int make_sparse(const char* path)
{
#ifdef _WIN32
    HANDLE h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "CreateFileA(%s) failed: %lu\n", path, (unsigned long)GetLastError()); return -1; }
    DWORD got = 0;
    /* Without the sparse flag NTFS would write gigabytes of zeros. */
    if (!DeviceIoControl(h, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &got, NULL)) {
        fprintf(stderr, "FSCTL_SET_SPARSE(%s) failed: %lu\n", path, (unsigned long)GetLastError());
        CloseHandle(h); return -2; }
    LARGE_INTEGER at; at.QuadPart = (LONGLONG)MARK_OFF;
    DWORD wr = 0;
    if (!SetFilePointerEx(h, at, NULL, FILE_BEGIN)) fprintf(stderr, "SetFilePointerEx failed: %lu\n", (unsigned long)GetLastError());
    else if (!WriteFile(h, "MARKtail", 8, &wr, NULL)) fprintf(stderr, "WriteFile failed: %lu\n", (unsigned long)GetLastError());
    int ok = (wr == 8);
    CloseHandle(h);
    return ok ? 0 : -1;
#else
    FILE* f = fopen(path, "wb");
    if (!f) return -1;
    int ok = fseeko(f, (off_t)MARK_OFF, SEEK_SET) == 0 && fwrite("MARKtail", 1, 8, f) == 8;
    return (fclose(f) == 0 && ok) ? 0 : -1;
#endif
}

int main(int argc, char** argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    static uint8_t mem[1 << 16];
    vm_base = mem; ppu_vm_size = sizeof mem;

    const char* dir = argc > 1 ? argv[1] : NULL;
#ifdef _WIN32
    char tmp[MAX_PATH];
    if (!dir) { DWORD n = GetTempPathA(sizeof tmp, tmp); if (n && n < sizeof tmp) { tmp[n - 1] = 0; dir = tmp; } }
#endif
    if (!dir) dir = getenv("TMPDIR");
    if (!dir) dir = "/tmp";
    char host[1100];
    snprintf(host, sizeof host, "%s/ps3recomp_fs_large_file.bin", dir);
#ifdef _WIN32
    SetUnhandledExceptionFilter(crash_report);
    _set_invalid_parameter_handler(crash_invalid_parameter);
    signal(SIGABRT, crash_signal);
    std::set_terminate(crash_terminate);
    /* DIAG (temporary): where this runs. */
    { char root[4] = ""; char fsname[64] = "?"; DWORD serial = 0, maxlen = 0, flags = 0;
      ULARGE_INTEGER freeb, totalb, totalfree;
      if (dir[1] == ':') { root[0] = dir[0]; root[1] = ':'; root[2] = '\\'; }
      if (*root && GetVolumeInformationA(root, NULL, 0, &serial, &maxlen, &flags, fsname, sizeof fsname))
          fprintf(stderr, "[diag] dir %s on %s\n", dir, fsname);
      if (*root && GetDiskFreeSpaceExA(root, &freeb, &totalb, &totalfree))
          fprintf(stderr, "[diag] free %llu MiB of %llu MiB\n",
                  (unsigned long long)freeb.QuadPart >> 20, (unsigned long long)totalb.QuadPart >> 20); }
#endif
    int mk = make_sparse(host);
#ifdef _WIN32
    fprintf(stderr, "[diag] make_sparse %d attrs=0x%lX\n", mk, (unsigned long)GetFileAttributesA(host));
    /* DIAG (temporary): the CRT calls of cellFsOpen/Lseek/Read on a second handle. */
    { int hfd = open(host, O_RDONLY | O_BINARY, 0666);
      FILE* f = hfd >= 0 ? fdopen(hfd, "rb") : NULL;
      fprintf(stderr, "[diag] open=%d fdopen=%p\n", hfd, (void*)f);
      if (f) {
          fprintf(stderr, "[diag] fseeki64=%d\n", _fseeki64(f, (int64_t)MARK_OFF, SEEK_SET));
          errno = 0;
          fprintf(stderr, "[diag] ftelli64=%lld ftell=%ld errno=%d\n", (long long)_ftelli64(f), ftell(f), errno);
          char b[8] = ""; size_t n = fread(b, 1, 4, f);
          fprintf(stderr, "[diag] fread=%zu %.4s\n", n, b);
          fclose(f); } }
      /* Deliberate crash, to exercise the report locally: FS_DIAG_CRASH=1. */
      if (getenv("FS_DIAG_CRASH")) { fprintf(stderr, "[diag] deliberate crash\n"); fflush(stderr);
          if (getenv("FS_DIAG_CRASH")[0] == '2') { volatile size_t n = strlen((const char*)0x1); (void)n; }
          volatile int* zero = 0; *zero = 1; }
#endif
    if (mk == -2) { remove(host); printf("SKIP: the filesystem under %s cannot hold a sparse file\n", dir); return 0; }
    if (mk != 0) { remove(host); printf("FAIL: could not create %s\n", host); return 1; }

    ppu_vfs_root = dir;
    const char* gpath = "/dev_hdd1/ps3recomp_fs_large_file.bin";
    strcpy((char*)mem + 0x100, gpath);
    ppu_context ctx;

    memset(&ctx, 0, sizeof ctx); ctx.gpr[3] = 0x100; ctx.gpr[4] = 0x400;
    cellFsStat(&ctx);
    CHECK((uint32_t)ctx.gpr[3] == 0, "cellFsStat returns CELL_OK (0x%08X)", (uint32_t)ctx.gpr[3]);
    CHECK(rd64(0x400 + 0x24) == FILE_SIZE, "cellFsStat size 0x%llX (want 0x%llX)",
          (unsigned long long)rd64(0x400 + 0x24), (unsigned long long)FILE_SIZE);

    memset(&ctx, 0, sizeof ctx); ctx.gpr[3] = 0x100; ctx.gpr[4] = 0 /* O_RDONLY */; ctx.gpr[5] = 0x500;
    cellFsOpen(&ctx);
    uint32_t fd = rd32(0x500);
    CHECK((uint32_t)ctx.gpr[3] == 0, "cellFsOpen returns CELL_OK (fd %u)", fd);
    if ((uint32_t)ctx.gpr[3] == 0) {
        memset(&ctx, 0, sizeof ctx); ctx.gpr[3] = fd; ctx.gpr[4] = MARK_OFF; ctx.gpr[5] = 0 /* SET */; ctx.gpr[6] = 0x508;
        cellFsLseek(&ctx);
        CHECK(rd64(0x508) == MARK_OFF, "cellFsLseek(SET) position 0x%llX (want 0x%llX)",
              (unsigned long long)rd64(0x508), (unsigned long long)MARK_OFF);

        memset(&ctx, 0, sizeof ctx); ctx.gpr[3] = fd; ctx.gpr[4] = 0x600; ctx.gpr[5] = 4; ctx.gpr[6] = 0x510;
        cellFsRead(&ctx);
        CHECK(rd64(0x510) == 4 && memcmp(mem + 0x600, "MARK", 4) == 0, "cellFsRead after the seek reads the marker");

        memset(&ctx, 0, sizeof ctx); ctx.gpr[3] = fd; ctx.gpr[4] = 0; ctx.gpr[5] = 2 /* END */; ctx.gpr[6] = 0x518;
        cellFsLseek(&ctx);
        CHECK(rd64(0x518) == FILE_SIZE, "cellFsLseek(END) position 0x%llX (want 0x%llX)",
              (unsigned long long)rd64(0x518), (unsigned long long)FILE_SIZE);

        memset(mem + 0x700, 0, 0x34);
        memset(&ctx, 0, sizeof ctx); ctx.gpr[3] = fd; ctx.gpr[4] = 0x700;
        cellFsFstat(&ctx);
        CHECK((uint32_t)ctx.gpr[3] == 0 && rd64(0x700 + 0x24) == FILE_SIZE, "cellFsFstat size 0x%llX (want 0x%llX)",
              (unsigned long long)rd64(0x700 + 0x24), (unsigned long long)FILE_SIZE);

        memset(&ctx, 0, sizeof ctx); ctx.gpr[3] = fd;
        cellFsClose(&ctx);
    }
    remove(host);
    printf("%s (%d failed)\n", fails ? "FAIL" : "PASS", fails);
    return fails ? 1 : 0;
}
