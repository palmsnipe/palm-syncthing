#include "scan_cache.h"
#include <assert.h>
#include <stddef.h>
#include <string.h>

int main(void)
{
    uint32_t slots[2 * SCANNED_SLOTS] = {0};
    uint32_t keys[5];
    size_t count = 0;
    /* Find five legal offsets that all start at the final slot. The
     * four-entry probe must wrap within the correct half of the cache. */
    for (uint32_t key = 2; key < 100000 && count < 5; key += 2)
        if (ScannedSlot(slots, key) == slots + SCANNED_SLOTS - 1)
            keys[count++] = key;
    assert(count == 5);
    assert(!MarkPeerScan(NULL, keys[0], SCANNED_DEFERRED));
    for (size_t i = 0; i < 4; ++i)
        assert(MarkPeerScan(slots, keys[i], SCANNED_DEFERRED));
    assert(!MarkPeerScan(slots, keys[4], SCANNED_DEFERRED));
    assert(!MarkPeerScan(slots, keys[4], 0));
    assert(!MarkPeerScan(slots, keys[4], SCANNED_SKIP));
    for (size_t i = 0; i < 4; ++i) {
        uint32_t local = keys[i] | SCANNED_LOCAL_KEY;
        *ScannedSlot(slots, local) = local | SCANNED_SKIP;
        assert(*ScannedSlot(slots, keys[i]) == (keys[i] | SCANNED_DEFERRED));
    }
    assert(*ScannedSlot(slots, keys[4]) != (keys[4] | SCANNED_DEFERRED));
    memset(slots, 0, sizeof(slots));
    assert(MarkPeerScan(slots, 2, SCANNED_SKIP));
    assert(*ScannedSlot(slots, 2) == (2 | SCANNED_SKIP));
    assert(MarkPeerScan(slots, 2, 0));
    assert(*ScannedSlot(slots, 2) == 2);
    assert(MarkPeerScan(slots, 2, SCANNED_INSTALLED));
    assert(*ScannedSlot(slots, 2) == (2 | SCANNED_INSTALLED));
    assert(MarkPeerScan(slots, 2, SCANNED_DEFERRED));
    assert(!MarkPeerScan(slots, 2, SCANNED_INSTALLED));
    /* The 68K local and peer record strides should not evict hundreds of
     * hints from a half-full table on a typical 512-file folder. */
    memset(slots, 0, sizeof(slots));
    for (uint32_t i = 0; i < 512; ++i) {
        uint32_t key = SCANNED_LOCAL_KEY | (56 + i * 422);
        *ScannedSlot(slots, key) = key;
        assert(MarkPeerScan(slots, 56 + i * 468, SCANNED_INSTALLED));
    }
    for (uint32_t i = 0; i < 512; ++i) {
        uint32_t key = SCANNED_LOCAL_KEY | (56 + i * 422);
        assert(*ScannedSlot(slots, key) == key);
        uint32_t peer = 56 + i * 468;
        assert(*ScannedSlot(slots, peer) == (peer | SCANNED_INSTALLED));
    }
    return 0;
}
