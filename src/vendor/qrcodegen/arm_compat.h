#ifndef PALMSYNCTHING_QRCODEGEN_ARM_COMPAT_H
#define PALMSYNCTHING_QRCODEGEN_ARM_COMPAT_H

#include <stddef.h>

#define assert(expression) ((void)0)
static inline int abs(int value) { return value < 0 ? -value : value; }
static inline long labs(long value) { return value < 0 ? -value : value; }
void *memset(void *dst, int value, size_t size);
void *memmove(void *dst, const void *src, size_t size);
void *memcpy(void *dst, const void *src, size_t size);
size_t strlen(const char *text);
char *strchr(const char *text, int byte);

#endif
