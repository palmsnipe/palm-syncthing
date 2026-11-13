#ifndef PALMSYNCTHING_MANIFEST_H
#define PALMSYNCTHING_MANIFEST_H

#include "bep.h"
#include "storage.h"

#define MANIFEST_BUCKETS 64

typedef struct {
    BepFile file;
    UInt32 blocks;
    UInt32 older;
    UInt8 version[32];
    Boolean usable;
} ManifestEntry;

typedef struct {
    FileRef file;
    Err error;
    UInt32 buckets[MANIFEST_BUCKETS];
    UInt32 end;
    UInt32 begin;
    UInt32 blocks;
    UInt32 next;
    UInt32 current;
    uint64_t covered;
    uint64_t blockEnd;
    UInt32 firstSize;
    UInt32 finalSize;
    Boolean blocksValid;
    Sha256 version;
} Manifest;

typedef enum {
    manifestFile, manifestSkip, manifestCollision, manifestDone, manifestIo
} ManifestResult;

void manifest_init(Manifest *manifest, FileRef file);
Boolean manifest_begin_file(Manifest *manifest);
Boolean manifest_add_block(Manifest *manifest, const BepBlock *block);
Boolean manifest_end_file(Manifest *manifest, const BepFile *file);
ManifestResult manifest_next(Manifest *manifest, ManifestEntry *entry);
Boolean manifest_block(const Manifest *manifest, UInt32 index, BepBlock *block);

#endif
