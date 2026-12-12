#ifndef PALM_SYNCTHING_SCAN_CACHE_H
#define PALM_SYNCTHING_SCAN_CACHE_H

#include <stdint.h>

/* Two equal tables, one each for local and peer offsets. Larger scans
 * can otherwise evict enough hints to force another full SD walk. */
#define SCANNED_BITS 10
#define SCANNED_MAX_BITS 12
typedef struct {
    uint16_t bits;
    uint32_t slots[];
} ScanOffsets;

#define SCANNED_BYTES(bits) (sizeof(ScanOffsets) + (2UL << (bits)) * sizeof(uint32_t))
/* Manifest offsets fit in a signed VFS seek and are word-aligned. The
 * high bit selects the local half on lookup. In the peer half it can
 * therefore flag an entry whose digest check is still outstanding. */
#define SCANNED_LOCAL_KEY UINT32_C(0x80000000)
#define SCANNED_DEFERRED UINT32_C(0x80000000)
#define SCANNED_SKIP UINT32_C(1)
#define SCANNED_INSTALLED (SCANNED_DEFERRED | SCANNED_SKIP)

static inline uint32_t *ScannedSlot(ScanOffsets *cache, uint32_t offset)
{
    uint16_t count = 1U << cache->bits;
    uint32_t *slots = cache->slots + (offset >> 31) * count;
    /* Spread both the 422-byte local and 468-byte peer record strides. */
    uint16_t slot = (offset * UINT32_C(0x7feb352d)) >> (32 - cache->bits);
    uint32_t mask = ~(SCANNED_SKIP | SCANNED_DEFERRED);
    for (uint16_t i = 1; i < 4 && slots[slot] && ((slots[slot] ^ offset) & mask); ++i)
        slot = (slot + 1) & (count - 1);
    return &slots[slot];
}

/* Never evict an outstanding check. With no room for another one, the
 * caller hashes the file now. Ordinary scan hints may still be evicted. */
static inline int MarkPeerScan(ScanOffsets *cache, uint32_t offset, uint32_t flags)
{
    if (!cache) return 0;
    uint32_t *slot = ScannedSlot(cache, offset);
    if ((*slot & SCANNED_INSTALLED) == SCANNED_DEFERRED) return 0;
    *slot = offset | flags;
    return 1;
}

#endif
