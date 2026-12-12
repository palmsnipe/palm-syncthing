#ifndef PALM_SYNCTHING_SCAN_CACHE_H
#define PALM_SYNCTHING_SCAN_CACHE_H

#include <stdint.h>

#define SCANNED_SLOTS 1024U
/* Manifest offsets fit in a signed VFS seek and are word-aligned. The
 * high bit selects the local half on lookup. In the peer half it can
 * therefore flag an entry whose digest check is still outstanding. */
#define SCANNED_LOCAL_KEY UINT32_C(0x80000000)
#define SCANNED_DEFERRED UINT32_C(0x80000000)
#define SCANNED_SKIP UINT32_C(1)
#define SCANNED_INSTALLED (SCANNED_DEFERRED | SCANNED_SKIP)

static inline uint32_t *ScannedSlot(uint32_t *slots, uint32_t offset)
{
    slots += (offset >> 31) * SCANNED_SLOTS;
    /* Spread both the 422-byte local and 468-byte peer record strides. */
    uint16_t slot = (offset * UINT32_C(0x7feb352d)) >> 22;
    uint32_t mask = ~(SCANNED_SKIP | SCANNED_DEFERRED);
    for (uint16_t i = 1; i < 4 && slots[slot] && ((slots[slot] ^ offset) & mask); ++i)
        slot = (slot + 1) & (SCANNED_SLOTS - 1);
    return &slots[slot];
}

/* Never evict an outstanding check. With no room for another one, the
 * caller hashes the file now. Ordinary scan hints may still be evicted. */
static inline int MarkPeerScan(uint32_t *slots, uint32_t offset, uint32_t flags)
{
    if (!slots) return 0;
    uint32_t *slot = ScannedSlot(slots, offset);
    if ((*slot & SCANNED_INSTALLED) == SCANNED_DEFERRED) return 0;
    *slot = offset | flags;
    return 1;
}

#endif
