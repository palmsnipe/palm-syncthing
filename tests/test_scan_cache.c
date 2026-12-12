#include "scan_cache.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>

static void test_size(uint16_t bits)
{
    uint32_t countPerTable = 1U << bits;
    ScanOffsets *cache = calloc(1, SCANNED_BYTES(bits));
    assert(cache);
    cache->bits = bits;
    uint32_t keys[5];
    size_t count = 0;
    /* Find five legal offsets that all start at the final slot. The
     * four-entry probe must wrap within the correct half of the cache. */
    for (uint32_t key = 2; key < 100000 && count < 5; key += 2)
        if (ScannedSlot(cache, key) == cache->slots + countPerTable - 1)
            keys[count++] = key;
    assert(count == 5);
    assert(!MarkPeerScan(NULL, keys[0], SCANNED_DEFERRED));
    for (size_t i = 0; i < 4; ++i)
        assert(MarkPeerScan(cache, keys[i], SCANNED_DEFERRED));
    assert(!MarkPeerScan(cache, keys[4], SCANNED_DEFERRED));
    assert(!MarkPeerScan(cache, keys[4], 0));
    assert(!MarkPeerScan(cache, keys[4], SCANNED_SKIP));
    for (size_t i = 0; i < 4; ++i) {
        uint32_t local = keys[i] | SCANNED_LOCAL_KEY;
        *ScannedSlot(cache, local) = local | SCANNED_SKIP;
        assert(*ScannedSlot(cache, keys[i]) == (keys[i] | SCANNED_DEFERRED));
    }
    assert(*ScannedSlot(cache, keys[4]) != (keys[4] | SCANNED_DEFERRED));
    memset(cache->slots, 0, 2 * countPerTable * sizeof(uint32_t));
    assert(MarkPeerScan(cache, 2, SCANNED_SKIP));
    assert(*ScannedSlot(cache, 2) == (2 | SCANNED_SKIP));
    assert(MarkPeerScan(cache, 2, 0));
    assert(*ScannedSlot(cache, 2) == 2);
    assert(MarkPeerScan(cache, 2, SCANNED_INSTALLED));
    assert(*ScannedSlot(cache, 2) == (2 | SCANNED_INSTALLED));
    assert(MarkPeerScan(cache, 2, SCANNED_DEFERRED));
    assert(!MarkPeerScan(cache, 2, SCANNED_INSTALLED));
    /* The 68K local and peer record strides should not evict hundreds of
     * hints from a half-full table. */
    memset(cache->slots, 0, 2 * countPerTable * sizeof(uint32_t));
    for (uint32_t i = 0; i < countPerTable / 2; ++i) {
        uint32_t key = SCANNED_LOCAL_KEY | (56 + i * 422);
        *ScannedSlot(cache, key) = key;
        assert(MarkPeerScan(cache, 56 + i * 468, SCANNED_INSTALLED));
    }
    for (uint32_t i = 0; i < countPerTable / 2; ++i) {
        uint32_t key = SCANNED_LOCAL_KEY | (56 + i * 422);
        assert(*ScannedSlot(cache, key) == key);
        uint32_t peer = 56 + i * 468;
        assert(*ScannedSlot(cache, peer) == (peer | SCANNED_INSTALLED));
    }
    free(cache);
}

int main(void)
{
    for (uint16_t bits = SCANNED_BITS; bits <= SCANNED_MAX_BITS; ++bits)
        test_size(bits);
    return 0;
}
