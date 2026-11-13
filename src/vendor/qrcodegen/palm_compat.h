#ifndef PALMSYNCTHING_QRCODEGEN_PALM_COMPAT_H
#define PALMSYNCTHING_QRCODEGEN_PALM_COMPAT_H

#include <PalmOS.h>

/* Palm applications use 16-bit int. The toolchain's libc uses 32-bit int. */
#define memset(dst, value, size) MemSet((dst), (size), (value))
#define memmove(dst, src, size) MemMove((dst), (src), (size))
#define memcpy(dst, src, size) MemMove((dst), (src), (size))
#define strchr(str, byte) StrChr((str), (byte))
#define strlen(str) StrLen(str)

#endif
