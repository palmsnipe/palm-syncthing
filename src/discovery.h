#ifndef PALMSYNCTHING_DISCOVERY_H
#define PALMSYNCTHING_DISCOVERY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "peer_address.h"

#define DISCOVERY_PORT 21027
#define DISCOVERY_PACKET_MAX 2048

typedef struct {
    uint8_t id[32];
    char address[PEER_ADDRESS_SIZE];
} DiscoveryPeer;

bool discovery_parse(const uint8_t *packet, size_t length, uint32_t source,
                     DiscoveryPeer *peer);

#endif
