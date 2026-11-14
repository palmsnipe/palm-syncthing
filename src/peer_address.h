#ifndef PALMSYNCTHING_PEER_ADDRESS_H
#define PALMSYNCTHING_PEER_ADDRESS_H

#include <stdbool.h>
#include <stdint.h>

#define PEER_ADDRESS_SIZE 22

bool peer_parse_address(const char *input, uint32_t *address, uint16_t *port);
void peer_format_address(uint32_t address, uint16_t port, char out[PEER_ADDRESS_SIZE]);

#endif
