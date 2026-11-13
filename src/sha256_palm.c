#include "sha256_palm.h"

#define SHA256_ARMLET_ID 1

static Boolean NativeSupported(void)
{
    UInt32 processor;
    if (FtrGet(sysFtrCreator, sysFtrNumProcessorID, &processor) != errNone) return false;
    switch (processor & sysFtrNumProcessorMask) {
    case sysFtrNumProcessorARM720T:
    case sysFtrNumProcessorARM7TDMI:
    case sysFtrNumProcessorARM920T:
    case sysFtrNumProcessorARM922T:
    case sysFtrNumProcessorARM925:
    case sysFtrNumProcessorXscale:
    case sysFtrNumProcessorARM925T:
    case sysFtrNumProcessorARM926EJS:
        return true;
    default:
        return false;
    }
}

void palm_sha256_update(const PalmSha256 *native, Sha256 *hash, const void *data,
                        UInt32 length)
{
    if (!native->entry || hash->buffered || length < 64) {
        sha256_update(hash, data, length);
        return;
    }
    UInt32 request[10];
    request[0] = (UInt32)data;
    request[1] = length / 64;
    MemMove(request + 2, hash->state, sizeof(hash->state));
    if (PceNativeCall(native->entry, request) != 1) {
        sha256_update(hash, data, length);
        return;
    }
    MemMove(hash->state, request + 2, sizeof(hash->state));
    UInt32 consumed = length & ~63UL;
    hash->byteCountLow += consumed;
    if (hash->byteCountLow < consumed) ++hash->byteCountHigh;
    sha256_update(hash, (const UInt8 *)data + consumed, length - consumed);
}

void palm_sha256_close(PalmSha256 *native)
{
    if (!native->resource) return;
    if (native->entry) MemHandleUnlock(native->resource);
    DmReleaseResource(native->resource);
    native->resource = NULL;
    native->entry = NULL;
}

void palm_sha256_open(PalmSha256 *native)
{
    if (!NativeSupported()) return;
    native->resource = DmGet1Resource('armc', SHA256_ARMLET_ID);
    if (!native->resource) return;
    native->entry = (NativeFuncType *)MemHandleLock(native->resource);
    if (!native->entry) {
        palm_sha256_close(native);
        return;
    }

    /* Check the native ABI, multiple blocks and a partial final block. */
    UInt8 input[129], expected[32], actual[32];
    Sha256 hash;
    for (UInt16 i = 0; i < sizeof(input); ++i) input[i] = (UInt8)i;
    sha256_init(&hash);
    sha256_update(&hash, input, sizeof(input));
    sha256_final(&hash, expected);
    sha256_init(&hash);
    palm_sha256_update(native, &hash, input, sizeof(input));
    sha256_final(&hash, actual);
    if (MemCmp(actual, expected, sizeof(actual)) != 0)
        palm_sha256_close(native);
}
