/* Authored guest bytes only. No game inputs are used. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#else
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <sys/mman.h>
#include <unistd.h>
#include <sys/time.h>
#endif
#include "../runtime/memory/vm.h"
#include "../runtime/memory/vm_watch.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

uint8_t* vm_base;
uint32_t ppu_vm_size, ppu_hle_inject_base;
#define AREA (64u << 20)
#ifdef _WIN32
#define THREAD DWORD WINAPI
#define THREAD_ARG LPVOID
#define SOCK SOCKET
#define CLOSESOCK closesocket
#else
#define THREAD void*
#define THREAD_ARG void*
#define SOCK int
#define CLOSESOCK close
#endif

struct work { uint32_t ea; int arm; uint64_t epoch; };
static THREAD worker(THREAD_ARG opaque)
{
    struct work* w = (struct work*)opaque;
    if (w->arm) w->epoch = vm_watch(w->ea, 16);
    else *(volatile uint8_t*)(vm_base + w->ea) = 0x37;
    return 0;
}
static void run_worker(struct work* w)
{
#ifdef _WIN32
    HANDLE t = CreateThread(NULL, 0, worker, w, 0, NULL);
    assert(t && WaitForSingleObject(t, 3000) == WAIT_OBJECT_0);
    CloseHandle(t);
#else
    pthread_t t;
    assert(pthread_create(&t, NULL, worker, w) == 0);
    assert(pthread_join(t, NULL) == 0);
#endif
}

static void file_write(uint32_t ea, int announce)
{
    FILE* f = tmpfile();
    assert(f && setvbuf(f, NULL, _IONBF, 0) == 0);
    unsigned char src[8192]; memset(src, 0x5a, sizeof src);
    assert(f && fwrite(src, 1, sizeof src, f) == sizeof src);
    rewind(f);
    if (announce) vm_note_write(ea, sizeof src);
    size_t n = fread(vm_base + ea, 1, sizeof src, f);
    if (announce) assert(n == sizeof src && vm_base[ea] == 0x5a);
    else assert(n != sizeof src);
    fclose(f);
}

static void socket_write(uint32_t ea)
{
    SOCK rx = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    SOCK tx = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in at; memset(&at, 0, sizeof at);
    at.sin_family = AF_INET; at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(rx, (struct sockaddr*)&at, sizeof at) == 0);
#ifdef _WIN32
    int len = sizeof at;
    DWORD timeout = 1000;
    assert(setsockopt(rx, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof timeout) == 0);
#else
    socklen_t len = sizeof at;
    struct timeval timeout = {1, 0};
    assert(setsockopt(rx, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) == 0);
#endif
    assert(getsockname(rx, (struct sockaddr*)&at, &len) == 0);
    const char message[] = "authored UDP bytes";
    assert(sendto(tx, message, sizeof message, 0, (struct sockaddr*)&at, sizeof at) == sizeof message);
    uint64_t e = vm_watch(ea, 64); assert(e);
    vm_note_write(ea, 64);
    struct work arm = {ea, 1, 1}; run_worker(&arm);
    assert(arm.epoch == 0);
    assert(recv(rx, (char*)vm_base + ea, 64, 0) == sizeof message);
    assert(memcmp(vm_base + ea, message, sizeof message) == 0);
    assert(!vm_clean_since(ea, 64, e) && vm_watch(ea, 64) == 0);
    CLOSESOCK(rx); CLOSESOCK(tx);
}

int main(int argc, char** argv)
{
#ifdef _WIN32
    SYSTEM_INFO si; GetSystemInfo(&si);
    uint32_t pg = si.dwPageSize;
    vm_base = (uint8_t*)VirtualAlloc(NULL, AREA, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    WSADATA data; assert(WSAStartup(MAKEWORD(2, 2), &data) == 0);
#else
    uint32_t pg = (uint32_t)sysconf(_SC_PAGESIZE);
    vm_base = mmap(NULL, AREA, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(vm_base != MAP_FAILED);
#endif
    assert(vm_base); ppu_vm_size = AREA;
    if (argc > 1 && !strcmp(argv[1], "off")) {
        assert(!vm_watch_enable() && !vm_watch_active());
        vm_note_write(0x100000, 32);
        assert(vm_commit(0x100000, pg) == CELL_OK);
        assert(vm_protect(0x100000, pg, 1, 1, 0) == CELL_OK);
        vm_base[0x100000] = 9;
        assert(vm_watch(0x100000, 32) == 0 && vm_base[0x100000] == 9);
        puts("PASS disabled memory behavior"); return 0;
    }
    assert(vm_watch_enable());
    uint32_t a = 0x100000;
    uint64_t e = vm_watch(a, pg * 2); assert(e);
    volatile uint8_t value = vm_base[a]; (void)value;
    assert(vm_clean_since(a, pg * 2, e));
    vm_base[a + pg] = 7;
    assert(vm_clean_since(a, pg, e) && !vm_clean_since(a + pg, pg, e));
    for (unsigned i = 0; i < 32; ++i) {
        e = vm_watch(a, 16); assert(e);
        struct work w = {a, 0, 0}; run_worker(&w);
        assert(vm_base[a] == 0x37 && !vm_clean_since(a, 16, e));
    }
    puts("PASS user writes and neighboring pages");

    uint32_t b = a + pg * 4;
    e = vm_watch(b, pg); assert(e);
    assert(vm_commit(b, pg) == CELL_OK && !vm_clean_since(b, pg, e));
    vm_base[b] = 0x48;
    assert(vm_protect(b, pg, 1, 0, 0) == CELL_OK && vm_watch(b, 16) == 0);
    assert(vm_protect(b, pg, 1, 1, 0) == CELL_OK && vm_watch(b, 16));
    vm_watch_change_begin(vm_base + b, pg);
    struct work arm = {b, 1, 1}; run_worker(&arm);
    assert(arm.epoch == 0);
    vm_watch_change_end(vm_base + b, pg, 1);
    assert(vm_watch(b, 16));
    vm_watch_forget_host(vm_base + b, pg, 0);
    assert(vm_watch(b, 16) == 0);
    assert(vm_commit(b, pg) == CELL_OK && vm_watch(b, 16));
    puts("PASS protection ownership and concurrent arming");

    uint32_t c = a + pg * 8;
    e = vm_watch(c, 8192); assert(e);
    file_write(c, 0); assert(vm_clean_since(c, 8192, e));
    file_write(c, 1); assert(!vm_clean_since(c, 8192, e));
    assert(vm_watch(c, 16) == 0);
    assert(vm_commit(c, pg) == CELL_OK && vm_watch(c, 16) == 0);
    socket_write(a + pg * 16);
    puts("PASS real file and socket writes");

    uint32_t d = a + pg * 24;
    e = vm_watch(d, 64); assert(e);
    int session = vm_preserve_begin(); assert(session);
    assert(vm_watch_preserve(d, 64));
    assert(vm_preserve_seal(session));
    vm_base[d] = 0x51;
    unsigned char snapshot[64]; uint32_t pages = 0;
    assert(vm_preserve_read(session, d, snapshot, sizeof snapshot, &pages) == 0);
    assert(snapshot[0] == 0 && pages == 1 && vm_base[d] == 0x51);
    vm_preserve_end(session);
    puts("PASS preserved authored bytes");
    return 0;
}
