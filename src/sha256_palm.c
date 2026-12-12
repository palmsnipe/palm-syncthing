#include "sha256_palm.h"
#include "resource.h"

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

static void CommitUpdate(Sha256 *hash, const UInt32 *state, const UInt8 *tail,
                         UInt32 length, UInt32 consumed)
{
    MemMove(hash->state, state, sizeof(hash->state));
    hash->buffered = 0;
    hash->byteCountLow += consumed;
    if (hash->byteCountLow < consumed) ++hash->byteCountHigh;
    sha256_update(hash, tail, length - consumed);
}

/* Complete a buffered block in a scratch copy so failure leaves both
 * hash contexts intact for the portable fallback. */
static UInt32 PreparePrefix(const Sha256 *hash, const void *data, UInt32 prefix,
                            UInt8 scratch[64])
{
    if (!prefix) return 0;
    MemMove(scratch, hash->buffer, hash->buffered);
    MemMove(scratch + hash->buffered, data, prefix);
    return (UInt32)scratch;
}

void palm_sha256_update(const PalmSha256 *native, Sha256 *hash, const void *data,
                        UInt32 length)
{
    UInt32 prefix = hash->buffered ? 64 - hash->buffered : 0;
    if (native->entry && length >= (prefix ? prefix : 64)) {
        UInt8 scratch[64];
        UInt32 blocks = (length - prefix) / 64;
        UInt32 consumed = prefix + blocks * 64;
        UInt32 request[12];
        request[0] = (UInt32)((const UInt8 *)data + prefix);
        request[1] = blocks;
        request[2] = PreparePrefix(hash, data, prefix, scratch);
        request[3] = 0;
        MemMove(request + 4, hash->state, sizeof(hash->state));
        if (PceNativeCall(native->entry, request) == 1) {
            CommitUpdate(hash, request + 4, (const UInt8 *)data + consumed, length, consumed);
            return;
        }
    }
    sha256_update(hash, data, length);
}

void palm_sha256_update_pair(const PalmSha256 *native, Sha256 *first, Sha256 *second,
                             const void *data, UInt32 length)
{
    UInt32 prefix = first->buffered ? 64 - first->buffered : 0;
    if (native->entry && first->buffered == second->buffered &&
        length >= (prefix ? prefix : 64)) {
        UInt8 scratch[2][64];
        UInt32 blocks = (length - prefix) / 64;
        UInt32 consumed = prefix + blocks * 64;
        UInt32 request[20];
        request[0] = (UInt32)((const UInt8 *)data + prefix);
        request[1] = blocks | SHA256_ARMLET_PAIR;
        request[2] = PreparePrefix(first, data, prefix, scratch[0]);
        request[3] = request[2];
        if (prefix && MemCmp(first->buffer, second->buffer, first->buffered) != 0)
            request[3] = PreparePrefix(second, data, prefix, scratch[1]);
        MemMove(request + 4, first->state, sizeof(first->state));
        MemMove(request + 12, second->state, sizeof(second->state));
        if (PceNativeCall(native->entry, request) == 1) {
            const UInt8 *tail = (const UInt8 *)data + consumed;
            CommitUpdate(first, request + 4, tail, length, consumed);
            CommitUpdate(second, request + 12, tail, length, consumed);
            return;
        }
    }
    palm_sha256_update(native, first, data, length);
    palm_sha256_update(native, second, data, length);
}

void palm_sha256_final(const PalmSha256 *native, Sha256 *hash, UInt8 digest[32])
{
    /* Both the encoded bit length and the digest use 68K byte order. Send
     * the final one or two blocks through the usual accelerated update,
     * including its portable fallback if the native call fails. */
    UInt32 bits[2] = {(hash->byteCountHigh << 3) | (hash->byteCountLow >> 29),
                      hash->byteCountLow << 3};
    UInt8 padding[72] = {0x80};
    UInt16 count = (hash->buffered < 56 ? 64 : 128) - hash->buffered;
    MemMove(padding + count - sizeof(bits), bits, sizeof(bits));
    palm_sha256_update(native, hash, padding, count);
    MemMove(digest, hash->state, sizeof(hash->state));
}

void palm_sha256_digest(const PalmSha256 *native, const void *data, UInt16 length,
                        UInt8 digest[32])
{
    if (native->entry) {
        UInt32 request[] = {(UInt32)data, length | SHA256_ARMLET_DIGEST, (UInt32)digest};
        if (PceNativeCall(native->entry, request) == 1) return;
    }
    Sha256 hash;
    sha256_init(&hash);
    sha256_update(&hash, data, length);
    sha256_final(&hash, digest);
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
    /* PalmTLS also has an armc/1. Use our own resource type so opening the
     * shared library cannot hide the SHA-256 code behind its resource DB. */
    native->resource = DmGetResource('psha', Sha256ArmletID);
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
    palm_sha256_final(native, &hash, actual);
    if (MemCmp(actual, expected, sizeof(actual)) != 0)
        palm_sha256_close(native);
}
