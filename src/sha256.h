#ifndef PALM_SYNCTHING_SHA256_H
#define PALM_SYNCTHING_SHA256_H

#include <stddef.h>
#include <stdint.h>

#define SHA256_ARMLET_PAIR UINT32_C(0x80000000)
#define SHA256_ARMLET_DIGEST UINT32_C(0x40000000)

typedef struct {
    uint32_t state[8];
    uint32_t byteCountLow;
    uint32_t byteCountHigh;
    unsigned buffered;
    uint8_t buffer[64];
} Sha256;

void sha256_init(Sha256 *hash);
void sha256_update(Sha256 *hash, const void *data, size_t length);
void sha256_final(Sha256 *hash, uint8_t digest[32]);

#endif
