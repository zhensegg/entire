#pragma once
#include <stddef.h>
void* tls_calloc(size_t count, size_t size);
void tls_free(void* ptr);
_Noreturn void abort(void);
