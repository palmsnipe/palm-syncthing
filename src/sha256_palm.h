#ifndef PALMSYNCTHING_SHA256_PALM_H
#define PALMSYNCTHING_SHA256_PALM_H

#include <PalmOS.h>
#include <PceNativeCall.h>
#include "sha256.h"

typedef struct {
    MemHandle resource;
    NativeFuncType *entry;
} PalmSha256;

void palm_sha256_open(PalmSha256 *native);
void palm_sha256_close(PalmSha256 *native);
void palm_sha256_update(const PalmSha256 *native, Sha256 *hash, const void *data,
                        UInt32 length);

void palm_sha256_update_pair(const PalmSha256 *native, Sha256 *first, Sha256 *second,
                             const void *data, UInt32 length);
void palm_sha256_final(const PalmSha256 *native, Sha256 *hash, UInt8 digest[32]);
void palm_sha256_digest(const PalmSha256 *native, const void *data, UInt16 length,
                        UInt8 digest[32]);

#endif
