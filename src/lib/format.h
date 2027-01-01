#ifndef ENTIRE_FORMAT_H
#define ENTIRE_FORMAT_H
#include "kernel/stddef.h"
#include <stdarg.h>

int snprintf(char* out, size_t size, const char* format, ...);
int vsnprintf(char* out, size_t size, const char* format, va_list args);
#endif
