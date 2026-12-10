/* Authored fixture of the period parser of libs/spurs/cellSpurs.c.
 *
 * tools/test_spurs_poll.py writes the statements of the production file into
 * SPURS_POLL_EXTRACT before this file compiles. The argument is the value of
 * SPURS_KERNEL_POLL_US; "-" sets no variable. The parser reads the variable
 * one time for each process, so each value is one run of the fixture. It
 * prints the period. No game input. No performance measurement. */
#include "../runtime/platform/win32_compat.h"   /* <windows.h> on Windows, the POSIX shims elsewhere */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint32_t u32;
typedef uint64_t u64;

#define SPURS_KERNEL_POLL_MS 1
#include SPURS_POLL_EXTRACT

int main(int argc, char** argv)
{
    const char* value = argc > 1 ? argv[1] : "-";
    int present = strcmp(value, "-") != 0;
#ifdef _WIN32
    _putenv_s("SPURS_KERNEL_POLL_US", present ? value : "");
#else
    if (present) setenv("SPURS_KERNEL_POLL_US", value, 1);
    else unsetenv("SPURS_KERNEL_POLL_US");
#endif
    printf("[poll] period=%llu\n", (unsigned long long)spurs_kernel_poll_us());
    return 0;
}
