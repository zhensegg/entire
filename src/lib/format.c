#include "format.h"

static int emit(char* out, size_t size, int* count, char ch) {
    if (*count == __INT_MAX__) return -1;
    if ((size_t)*count + 1 < size) out[*count] = ch;
    ++*count;
    return 0;
}

// Bounded C formatting for the conversions currently used by imported
// applications. Unsupported conversions fail without consuming arguments.
int vsnprintf(char* out, size_t size, const char* format, va_list args) {
    int count = 0, error = 0;
    while (*format && !error) {
        char c = *format++;
        if (c != '%') { error = emit(out, size, &count, c); continue; }
        c = *format;
        if (!c) { error = -1; break; }
        format++;
        if (c == 's') {
            const char* text = va_arg(args, const char*);
            if (!text) text = "(null)";
            while (*text && !error) error = emit(out, size, &count, *text++);
        } else if (c == 'c' || c == '%') {
            error = emit(out, size, &count, c == 'c' ? va_arg(args, int) : '%');
        } else if (c == 'd' || c == 'u' || c == 'x' || c == 'X') {
            unsigned base = c == 'x' || c == 'X' ? 16 : 10;
            const char* digits = c == 'X' ? "0123456789ABCDEF" : "0123456789abcdef";
            unsigned n;
            if (c == 'd') {
                int value = va_arg(args, int);
                n = value;
                if (value < 0) { error = emit(out, size, &count, '-'); n = 0u - n; }
            } else n = va_arg(args, unsigned);
            char reverse[16];
            unsigned used = 0;
            do { reverse[used++] = digits[n % base]; n /= base; } while (n);
            while (used && !error) error = emit(out, size, &count, reverse[--used]);
        } else error = -1;
    }
    if (size) out[(size_t)count < size ? (size_t)count : size - 1] = 0;
    return error ? -1 : count;
}

int snprintf(char* out, size_t size, const char* format, ...) {
    va_list args;
    va_start(args, format);
    int result = vsnprintf(out, size, format, args);
    va_end(args);
    return result;
}
