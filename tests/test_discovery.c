#include "discovery.h"

#include <assert.h>
#include <string.h>

static uint8_t *Address(uint8_t *out, const char *url)
{
    size_t size = strlen(url);
    *out++ = 0x12;
    *out++ = (uint8_t)size;
    memcpy(out, url, size);
    return out + size;
}

int main(void)
{
    uint8_t frame[256] = {0x2e, 0xa7, 0xd9, 0x0b, 0x0a, 32, 1};
    uint8_t *start = frame + 38;
    DiscoveryPeer peer;
    const uint32_t source = 0xc0a80135;
    uint8_t *end = Address(start, "quic://192.168.1.53:22000");
    assert(!discovery_parse(frame, end - frame, source, &peer));
    end = Address(end, "tcp://192.168.1.54:22000");
    end = Address(end, "tcp4://0.0.0.0:23456");
    *end++ = 0x18;
    *end++ = 0x80;
    *end++ = 0x01;
    assert(discovery_parse(frame, end - frame, source, &peer));
    assert(memcmp(peer.id, frame + 6, sizeof(peer.id)) == 0);
    assert(strcmp(peer.address, "192.168.1.53:23456") == 0);
    assert(!discovery_parse(frame, end - frame - 1, source, &peer));
    frame[0] = 0;
    assert(!discovery_parse(frame, end - frame, source, &peer));
    frame[0] = 0x2e;

    end = Address(start, "tcp://[::]:65535");
    assert(discovery_parse(frame, end - frame, 0xdfffffff, &peer));
    assert(strcmp(peer.address, "223.255.255.255:65535") == 0);
    end = Address(start, "tcp://:0");
    assert(!discovery_parse(frame, end - frame, source, &peer));
    end = Address(start, "tcp://192.168.1.53");
    assert(!discovery_parse(frame, end - frame, source, &peer));
    frame[5] = 31;
    assert(!discovery_parse(frame, end - frame, source, &peer));
    return 0;
}
