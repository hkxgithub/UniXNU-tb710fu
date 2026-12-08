/* Stub: see IOKit/OSObject.h. */
#ifndef STUB_LIBKERN_H
#define STUB_LIBKERN_H
#include <stddef.h>

int printf(const char *format, ...);

/* The kernel builds these as builtins. The host parse needs the declarations so the package can call
 * them without pulling in a hosted <string.h>, which the kernel translation unit must not include. */
void *memcpy(void *to, const void *from, size_t length);
void *memset(void *to, int value, size_t length);
void *memmove(void *to, const void *from, size_t length);
int memcmp(const void *a, const void *b, size_t length);

#endif
