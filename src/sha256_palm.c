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
    UInt32 prefix = hash->buffered ? 64 - hash->buffered : 0;
    if (!native->entry || length < prefix + 64) {
        sha256_update(hash, data, length);
        return;
    }
    /* Finish a partial block from the previous write, then pass the bulk of
     * this fragment to ARM without copying it. The ARMlet uses byte loads. */
    if (prefix) {
        sha256_update(hash, data, prefix);
        data = (const UInt8 *)data + prefix;
        length -= prefix;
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

void palm_sha256_update_pair(const PalmSha256 *native, Sha256 *first, Sha256 *second,
                             const void *data, UInt32 length)
{
    UInt32 prefix = first->buffered ? 64 - first->buffered : 0;
    /* Different block boundaries need independent schedules. */
    if (!native->entry || first->buffered != second->buffered ||
        length < prefix + 64) {
        palm_sha256_update(native, first, data, length);
        palm_sha256_update(native, second, data, length);
        return;
    }
    if (prefix) {
        sha256_update(first, data, prefix);
        sha256_update(second, data, prefix);
        data = (const UInt8 *)data + prefix;
        length -= prefix;
    }
    UInt32 request[18];
    request[0] = (UInt32)data;
    request[1] = (length / 64) | SHA256_ARMLET_PAIR;
    MemMove(request + 2, first->state, sizeof(first->state));
    MemMove(request + 10, second->state, sizeof(second->state));
    if (PceNativeCall(native->entry, request) != 1) {
        sha256_update(first, data, length);
        sha256_update(second, data, length);
        return;
    }
    UInt32 consumed = length & ~63UL;
    MemMove(first->state, request + 2, sizeof(first->state));
    MemMove(second->state, request + 10, sizeof(second->state));
    first->byteCountLow += consumed;
    second->byteCountLow += consumed;
    if (first->byteCountLow < consumed) ++first->byteCountHigh;
    if (second->byteCountLow < consumed) ++second->byteCountHigh;
    sha256_update(first, (const UInt8 *)data + consumed, length - consumed);
    sha256_update(second, (const UInt8 *)data + consumed, length - consumed);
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

    /* Check the native ABI, fragmented input, and a partial final block.
     * The offset exercises an input address without word alignment. */
    UInt8 buffer[194], expected[32], actual[32];
    const UInt16 length = sizeof(buffer) - 1;
    UInt8 *input = buffer + 1;
    Sha256 hash;
    for (UInt16 i = 0; i < length; ++i) input[i] = (UInt8)i;
    sha256_init(&hash);
    sha256_update(&hash, input, length);
    sha256_final(&hash, expected);
    sha256_init(&hash);
    palm_sha256_update(native, &hash, input, 13);
    palm_sha256_update(native, &hash, input + 13, length - 13);
    sha256_final(&hash, actual);
    if (MemCmp(actual, expected, sizeof(actual)) != 0)
        palm_sha256_close(native);
}
