#ifndef PALM_SYNCTHING_MANIFEST_COMPACT_H
#define PALM_SYNCTHING_MANIFEST_COMPACT_H

#include "manifest.h"
#include "segments.h"

/* Limit synchronous work at folder open. A false positive in the estimator
 * only costs a bounded pass that counts exact matches before any write. */
static inline Boolean manifest_should_compact(const Manifest *source, UInt32 entries)
{
    return entries >= 32 && entries <= 2048 && source->end <= 2UL * 1024 * 1024 &&
        source->superseded * 4 >= entries;
}

/* Before the first traversal, with no live references to manifest offsets.
 * Target is empty. Caller verifies the digest after reopening the new file
 * before publishing. A false result leaves the source authoritative. */
Boolean manifest_compact(const CodeSegments *code, Manifest *source, FileRef target,
                         uint64_t indexId, uint64_t sequence, UInt32 entries,
                         const PalmSha256 *native, UInt8 digest[32]);

#endif
