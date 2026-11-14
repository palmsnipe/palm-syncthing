#include <stddef.h>
#include "qr_armlet.h"

/* The arm-none-eabi compiler in Palm Toolchain has no target libc. */

void *memset(void *dst, int value, size_t size)
{
    uint8_t *bytes = dst;
    while (size--) *bytes++ = (uint8_t)value;
    return dst;
}

void *memmove(void *dst, const void *src, size_t size)
{
    uint8_t *out = dst;
    const uint8_t *in = src;
    if ((uintptr_t)out <= (uintptr_t)in) {
        for (size_t i = 0; i < size; ++i) out[i] = in[i];
    } else {
        while (size) {
            --size;
            out[size] = in[size];
        }
    }
    return dst;
}

size_t strlen(const char *text)
{
    const char *end = text;
    while (*end) ++end;
    return (size_t)(end - text);
}

char *strchr(const char *text, int byte)
{
    do {
        if ((uint8_t)*text == (uint8_t)byte) return (char *)text;
    } while (*text++);
    return NULL;
}

uint32_t __attribute__((section(".text.entry"))) qr_armlet_entry(
    const void *state, DeviceQrRequest *request, const void *call68k)
{
    (void)state;
    (void)call68k;
    uint8_t scratch[DEVICE_QR_BYTES];
    uint8_t segments[DEVICE_QR_ID_BYTES];
    struct qrcodegen_Segment segment = qrcodegen_makeAlphanumeric(request->id, segments);
    return qrcodegen_encodeSegmentsAdvanced(&segment, 1, qrcodegen_Ecc_MEDIUM,
        qrcodegen_VERSION_MIN, DEVICE_QR_VERSION, qrcodegen_Mask_AUTO, false,
        scratch, request->qr);
}
