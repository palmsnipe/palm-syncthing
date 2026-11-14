#include "discovery.h"

static bool Varint(const uint8_t **cursor, const uint8_t *end, uint64_t *value)
{
    *value = 0;
    for (unsigned shift = 0; shift < 64 && *cursor < end; shift += 7) {
        uint8_t byte = *(*cursor)++;
        if (shift == 63 && byte > 1) return false;
        *value |= (uint64_t)(byte & 0x7f) << shift;
        if (!(byte & 0x80)) return true;
    }
    return false;
}

static bool Match(const uint8_t *input, size_t length, const char *prefix, size_t size)
{
    if (length < size) return false;
    for (size_t i = 0; i < size; ++i)
        if (input[i] != (uint8_t)prefix[i]) return false;
    return true;
}

/* Prefer an address matching the sender on a multihomed peer. */
static unsigned Endpoint(const uint8_t *url, size_t length, uint32_t source,
                         char result[PEER_ADDRESS_SIZE])
{
    size_t prefix;
    if (Match(url, length, "tcp://", 6)) prefix = 6;
    else if (Match(url, length, "tcp4://", 7)) prefix = 7;
    else return 0;
    url += prefix;
    length -= prefix;
    uint32_t ip;
    uint16_t port;
    char text[PEER_ADDRESS_SIZE];
    if (!length || length >= sizeof(text)) return 0;
    bool wildcard = url[0] == ':' || Match(url, length, "0.0.0.0:", 8) ||
                    (prefix == 6 && Match(url, length, "[::]:", 5));
    if (wildcard) {
        size_t colon = url[0] == ':' ? 0 : url[0] == '[' ? 4 : 7;
        size_t portLen = length - colon;
        if (portLen > 6) return 0;
        peer_format_address(source, 0, text);
        size_t base = 0;
        while (text[base]) ++base;
        for (size_t i = 0; i < portLen; ++i) {
            if (!url[colon + i]) return 0;
            text[base + i] = (char)url[colon + i];
        }
        text[base + portLen] = 0;
    } else {
        bool hasPort = false;
        for (size_t i = 0; i < length; ++i) {
            if (!url[i]) return 0;
            if (url[i] == ':') hasPort = true;
            text[i] = (char)url[i];
        }
        if (!hasPort) return 0;
        text[length] = 0;
    }
    if (!peer_parse_address(text, &ip, &port)) return 0;
    peer_format_address(ip, port, result);
    return ip == source ? 2 : 1;
}

bool discovery_parse(const uint8_t *packet, size_t length, uint32_t source,
                     DiscoveryPeer *peer)
{
    if (length < 4 || length > DISCOVERY_PACKET_MAX || packet[0] != 0x2e ||
        packet[1] != 0xa7 || packet[2] != 0xd9 || packet[3] != 0x0b) return false;
    const uint8_t *cursor = packet + 4, *end = packet + length;
    const uint8_t *id = NULL;
    unsigned score = 0;
    DiscoveryPeer result = {0};
    while (cursor < end) {
        uint64_t key, value;
        if (!Varint(&cursor, end, &key) || key < 8 || key > UINT32_MAX) return false;
        unsigned wire = (unsigned)key & 7;
        uint32_t field = (uint32_t)(key >> 3);
        if ((field == 1 || field == 2) && wire != 2) return false;
        if (field == 3 && wire != 0) return false;
        switch (wire) {
        case 0:
            if (!Varint(&cursor, end, &value)) return false;
            continue;
        case 1: value = 8; break;
        case 2:
            if (!Varint(&cursor, end, &value)) return false;
            break;
        case 5: value = 4; break;
        default: return false;
        }
        if (value > (size_t)(end - cursor)) return false;
        if (field == 1) {
            if (id || value != sizeof(result.id)) return false;
            id = cursor;
        } else if (field == 2) {
            char address[PEER_ADDRESS_SIZE];
            unsigned rank = Endpoint(cursor, (size_t)value, source, address);
            if (rank > score) {
                score = rank;
                size_t i = 0;
                do {
                    result.address[i] = address[i];
                } while (address[i++]);
            }
        }
        cursor += (size_t)value;
    }
    if (!id || !score) return false;
    bool nonzero = false;
    for (size_t i = 0; i < sizeof(result.id); ++i) {
        result.id[i] = id[i];
        nonzero |= id[i] != 0;
    }
    if (!nonzero) return false;
    *peer = result;
    return true;
}
