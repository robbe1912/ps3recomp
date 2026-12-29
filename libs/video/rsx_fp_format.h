/* snprintf for the text of the fragment programs: the same bytes and the same return
 * value, without the locale work of the C runtime. One program needs thousands of
 * short pieces, and translating it runs on the renderer thread at a pipeline miss.
 * Handles %s %c %u %d and %%; any other conversion goes to vsnprintf. */
#ifndef RSX_FP_FORMAT_H
#define RSX_FP_FORMAT_H
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 3, 4)))
#endif
static int rsx_fp_format(char* out, size_t capacity, const char* format, ...)
{
    va_list args;
    for (const char* p = format; (p = strchr(p, '%')) != NULL; p += 2)
        if (p[1] != 's' && p[1] != 'c' && p[1] != 'u' && p[1] != 'd' && p[1] != '%') {
            va_start(args, format);
            const int n = vsnprintf(out, capacity, format, args);
            va_end(args);
            return n;
        }
    size_t n = 0;                           /* the full length, also past the end */
    va_start(args, format);
    for (const char* p = format; *p;) {
        char digits[16];
        const char* piece = p;
        size_t length;
        if (*p != '%') {
            const char* next = strchr(p, '%');
            length = next ? (size_t)(next - p) : strlen(p);
            p += length;
        } else {
            const char kind = p[1];
            p += 2;
            if (kind == 's') {
                piece = va_arg(args, const char*);
                length = strlen(piece);
            } else if (kind == 'c') {
                digits[0] = (char)va_arg(args, int);
                piece = digits; length = 1;
            } else if (kind == '%') {
                piece = "%"; length = 1;
            } else {
                unsigned value;
                int negative = 0;
                if (kind == 'd') {
                    const int number = va_arg(args, int);
                    negative = number < 0;
                    value = negative ? 0u - (unsigned)number : (unsigned)number;
                } else value = va_arg(args, unsigned);
                char* at = digits + sizeof(digits);
                do *--at = (char)('0' + value % 10u); while (value /= 10u);
                if (negative) *--at = '-';
                piece = at; length = (size_t)(digits + sizeof(digits) - at);
            }
        }
        if (n < capacity) memcpy(out + n, piece, length < capacity - n ? length : capacity - n);
        n += length;
    }
    va_end(args);
    if (capacity) out[n < capacity ? n : capacity - 1] = '\0';
    return (int)n;
}
#endif
