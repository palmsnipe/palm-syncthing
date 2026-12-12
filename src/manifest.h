#ifndef PALMSYNCTHING_MANIFEST_H
#define PALMSYNCTHING_MANIFEST_H

#include "bep.h"
#include "storage.h"

#define MANIFEST_BUCKETS 64
#define MANIFEST_CACHE_BITS 10
#define MANIFEST_MAX_BITS 11

typedef struct {
    UInt32 offset, older, pathHash;
} ManifestLink;

/* One table per index. Two maximum-size tables fit in one Palm allocation. */
typedef struct {
    UInt16 bits;
    ManifestLink slots[];
} ManifestLinks;

#define MANIFEST_LINK_BYTES(bits) (sizeof(ManifestLinks) + (1UL << (bits)) * sizeof(ManifestLink))

typedef struct {
    BepFile file;
    UInt32 blocks;
    UInt32 older;
    UInt8 version[32];
    Boolean usable;
    UInt16 checksum;
    uint64_t advertised;
} ManifestEntry;

/* A read-only view into an earlier entry in the append-only peer index. */
typedef struct {
    UInt32 start, count;
} ManifestBlocks;

typedef struct {
    FileRef file;
    ManifestLinks *links; /* Optional cache owned by the folder pass. */
    Err error;
    UInt32 buckets[MANIFEST_BUCKETS];
    UInt32 superseded; /* Estimated revisions older than the newest two. */
    UInt32 end;
    UInt32 begin;
    UInt32 blocks;
    UInt32 next;
    UInt32 current;
    uint64_t blockEnd;
    BepBlock first; /* Delay the first block until we know the final header. */
    UInt32 finalSize;
    Boolean blocksValid, replayable;
    UInt8 checkpointSlot;
    Sha256 version;
} Manifest;

typedef enum {
    manifestFile, manifestSkip, manifestCollision, manifestDone, manifestIo
} ManifestResult;

/* links is NULL or a table with bits set and all slots zeroed. */
Boolean manifest_open(Manifest *manifest, FileRef file, uint64_t indexId, uint64_t maxSequence,
                      uint64_t *sequence, UInt32 *entries, ManifestLinks *links);
Boolean manifest_checkpoint(Manifest *manifest, uint64_t indexId, uint64_t sequence);
void manifest_discard_checkpoint(Manifest *manifest);
void manifest_begin_file(Manifest *manifest);
Boolean manifest_add_block(Manifest *manifest, const BepBlock *block);
Boolean manifest_end_file(Manifest *manifest, const BepFile *file);
ManifestResult manifest_next(Manifest *manifest, ManifestEntry *entry);
void manifest_rewind(Manifest *manifest);
Boolean manifest_block(const Manifest *manifest, UInt32 index, BepBlock *block);
void manifest_previous_blocks(Manifest *manifest, const ManifestEntry *entry,
                              const PalmStorage *store, ManifestBlocks *previous);
/* Only a mismatch can skip a candidate. A match still requires checking the SD bytes. */
Boolean manifest_block_differs(const Manifest *manifest, const ManifestBlocks *previous,
                               UInt32 index, const BepBlock *block);
StorageResult manifest_plan_patch(const Manifest *manifest, const ManifestEntry *entry,
                                  const ManifestBlocks *previous, PalmStorage *store);
Boolean manifest_advertise(Manifest *manifest, uint64_t indexId);
/* A peer can send a newer index entry before requesting its last verified
 * copy. Select the latest entry actually offered in this session. */
Boolean manifest_find_advertised(Manifest *manifest, const Char *path, ManifestEntry *entry,
                                 uint64_t indexId);
Boolean manifest_find_checked(Manifest *manifest, const Char *path, ManifestEntry *entry,
                              Boolean *found);

#endif
