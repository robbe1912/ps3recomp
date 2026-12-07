/* Execute the production task image size helpers of libs/spurs/cellSpurs.c
 * with the production spu_elf_image_size of runtime/spu/spu_workload.c.
 * tools/test_spurs_task_image_size.py inserts their text at the WORKLOAD and
 * PRODUCTION placeholders. The kept size must equal a new measurement for every image,
 * and must spare the measurement only while no byte the size reads changes.
 * Exit 0 = every case holds; 1 = a case failed. */
#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "win32_compat.h"

@WORKLOAD@

/* Every measurement of the production size function that the helpers make. */
static unsigned g_measurements;
#define spu_elf_image_size(a, m) (g_measurements++, spu_elf_image_size(a, m))
@PRODUCTION@
#undef spu_elf_image_size

#define LIMIT 0x200000u

static int failures;
static void check(int ok, const char* what)
{
    if (!ok) { failures++; fprintf(stderr, "FAIL %s\n", what); }
}

static void put32(uint8_t* p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static void put16(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }

/* An ELF32 big-endian image of `bytes` bytes: one program header at 0x40 for
 * file bytes that end at seg_end, three section headers at 0x100, a data
 * section at sect_at of sect_size bytes, and a NOBITS section. */
static uint8_t* elf_new(size_t bytes, uint32_t seg_end, uint32_t sect_at, uint32_t sect_size)
{
    uint8_t* im = (uint8_t*)calloc(1, bytes);
    if (!im) exit(3);
    memcpy(im, "\x7F" "ELF\x01\x02", 6);
    put32(im + 0x1C, 0x40);
    put32(im + 0x20, 0x100);
    put16(im + 0x2A, 0x20);
    put16(im + 0x2C, 1);
    put16(im + 0x2E, 0x28);
    put16(im + 0x30, 3);
    put32(im + 0x40 + 0x04, 0x1000);
    put32(im + 0x40 + 0x10, seg_end - 0x1000);
    put32(im + 0x100 + 0x28 + 0x04, 1);
    put32(im + 0x100 + 0x28 + 0x10, sect_at);
    put32(im + 0x100 + 0x28 + 0x14, sect_size);
    put32(im + 0x100 + 2 * 0x28 + 0x04, 8);
    return im;
}

/* The size of the helpers must equal a new measurement of the same image. */
static size_t size_of(const uint8_t* im)
{
    size_t size = task_image_size(im);
    check(size == spu_elf_image_size(im, LIMIT), "kept size equals a new measurement");
    return size;
}

static uint8_t* shared;
static unsigned run(unsigned k)
{
    (void)k;
    for (unsigned i = 0; i < 2000; i++)
        if (task_image_size(shared) != 0x2000) return 0;
    return 1;
}

#ifdef _WIN32
static DWORD WINAPI worker(LPVOID arg) { return run((unsigned)(uintptr_t)arg); }
#else
static void* worker(void* arg) { return (void*)(uintptr_t)run((unsigned)(uintptr_t)arg); }
#endif

int main(int argc, char** argv)
{
    if (argc == 2 && strcmp(argv[1], "--trace-unset") == 0) {
        int first = taskset_trace_enabled();
#ifdef _WIN32
        _putenv("SPURS_TASKSET_TRACE=1");
#else
        setenv("SPURS_TASKSET_TRACE", "1", 1);
#endif
        check(first == 0, "switch unset: the trace is off");
        check(taskset_trace_enabled() == 0, "switch set after the first read: the trace stays off");
    } else if (argc == 2 && strcmp(argv[1], "--trace-set") == 0) {
        check(taskset_trace_enabled() == 1, "switch set: the trace is on");
    } else if (argc == 2 && strcmp(argv[1], "--threads") == 0) {
        shared = elf_new(0x4000, 0x1800, 0x1FC0, 0x40);
        check(size_of(shared) == 0x2000 && size_of(shared) == 0x2000, "image kept before the threads");
#ifdef _WIN32
        HANDLE th[4];
        for (unsigned i = 0; i < 4; i++) {
            th[i] = CreateThread(NULL, 0, worker, (LPVOID)(uintptr_t)i, 0, NULL);
            check(th[i] != NULL, "start a thread");
        }
        for (unsigned i = 0; i < 4; i++) {
            check(WaitForSingleObject(th[i], 60000) == WAIT_OBJECT_0, "join a thread");
            DWORD code = 0;
            check(GetExitCodeThread(th[i], &code) && code == 1, "every thread read the kept size");
            CloseHandle(th[i]);
        }
#else
        pthread_t th[4];
        for (unsigned i = 0; i < 4; i++) check(pthread_create(&th[i], NULL, worker, (void*)(uintptr_t)i) == 0, "start a thread");
        for (unsigned i = 0; i < 4; i++) {
            void* code = NULL;
            check(pthread_join(th[i], &code) == 0, "join a thread");
            check((unsigned)(uintptr_t)code == 1, "every thread read the kept size");
        }
#endif
        check(s_task_image == shared, "the threads left the image kept");
    } else {
        uint8_t* a = elf_new(0x4000, 0x1800, 0x1FC0, 0x40);
        unsigned m = g_measurements;
        check(size_of(a) == 0x2000, "first size");
        check(s_task_image == NULL, "one measurement keeps nothing");
        check(size_of(a) == 0x2000, "second size");
        check(s_task_image == a && g_measurements == m + 2, "the second measurement in a row keeps the image");
        check(size_of(a) == 0x2000 && size_of(a) == 0x2000, "kept size");
        check(g_measurements == m + 2, "an unchanged image is not measured again");

        /* 1. A byte of the file data: no byte the size reads changed. */
        a[0x1000] ^= 0xFF;
        check(size_of(a) == 0x2000 && g_measurements == m + 2, "a data byte change keeps the kept size");

        /* 2. A section header byte: the size grows, and the image is kept again. */
        m = g_measurements;
        put32(a + 0x100 + 0x28 + 0x14, 0x80);
        check(size_of(a) == 0x2040 && g_measurements == m + 1, "a section header change gives a new size");
        check(size_of(a) == 0x2040 && g_measurements == m + 1, "kept again after the change");

        /* 3. A program header byte: the size follows the segment. */
        m = g_measurements;
        put32(a + 0x40 + 0x10, 0x1800);
        check(size_of(a) == 0x2800 && g_measurements == m + 1, "a program header change gives a new size");
        check(size_of(a) == 0x2800 && g_measurements == m + 1, "kept again after the change");

        /* 4. An ELF header byte: the section entry size. */
        m = g_measurements;
        put16(a + 0x2E, 0x50);
        check(size_of(a) == 0x2800 && g_measurements == m + 1, "an ELF header change is measured again");

        /* 5. A section table above the copy limit: measured every time. */
        uint8_t* c = elf_new(0x8000, 0x1800, 0x1FC0, 0x40);
        put16(c + 0x30, 200);
        m = g_measurements;
        check(size_of(c) == 0x2040 && size_of(c) == 0x2040 && size_of(c) == 0x2040, "size above the copy limit");
        check(g_measurements == m + 3 && s_task_image != c, "a table above the copy limit is measured every time");

        /* 6. A small entry size: the copy cannot hold every byte the size reads. */
        uint8_t* d = elf_new(0x4000, 0x1800, 0x1FC0, 0x40);
        put16(d + 0x2E, 0x10);
        m = g_measurements;
        size_of(d); size_of(d); size_of(d);
        check(g_measurements == m + 3 && s_task_image != d, "a small entry size is measured every time");

        /* 7. A table outside the measured bytes: measured every time. */
        uint8_t* f = elf_new(LIMIT + 0x1000, 0x1800, 0x1FC0, 0x40);
        put32(f + 0x20, LIMIT);
        m = g_measurements;
        check(size_of(f) == LIMIT && size_of(f) == LIMIT, "table at the limit");
        check(g_measurements == m + 2 && s_task_image != f, "a table outside the measured bytes is measured every time");
        /* 8. A section past the limit: the size is the limit, kept. Image g
         * exists before f is freed, so it cannot get the address of f: an
         * image at the address of the last measurement counts as second. */
        uint8_t* g = elf_new(LIMIT + 0x1000, 0x1800, 0x1FF000, 0x20000);
        free(f);
        m = g_measurements;
        check(size_of(g) == LIMIT && size_of(g) == LIMIT, "size past the limit");
        check(size_of(g) == LIMIT && g_measurements == m + 2, "a size past the limit is kept");
        free(g);

        /* 9. No image and a bad magic give no size. */
        check(task_image_size(NULL) == 0 && spu_elf_image_size(NULL, LIMIT) == 0, "no image");
        uint8_t* e = elf_new(0x4000, 0x1800, 0x1FC0, 0x40);
        e[0] = 0;
        check(size_of(e) == 0, "bad magic");
    }
    printf(failures ? "FAILED %d\n" : "PASS\n", failures);
    return failures ? 1 : 0;
}
