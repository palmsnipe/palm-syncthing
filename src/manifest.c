#include "manifest_format.h"

static Boolean WriteAt(Manifest *manifest, UInt32 offset, const void *data, UInt32 length)
{
    UInt32 actual = 0;
    if (offset > MAX_OFFSET || length > MAX_OFFSET - offset ||
        !SeekAt(manifest->file, offset)) {
        manifest->error = vfsErrBadData;
        return false;
    }
    manifest->error = VFSFileWrite(manifest->file, length, data, &actual);
    if (manifest->error == errNone && actual != length)
        manifest->error = vfsErrVolumeFull;
    return manifest->error == errNone;
}

static Boolean SamePath(const Char *a, const Char *b)
{
    while (*a && Fold((UInt8)*a) == Fold((UInt8)*b)) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static ManifestLink *LinkSlot(Manifest *manifest, UInt32 offset)
{
    ManifestLinks *cache = manifest->links;
    if (!cache) return NULL;
    ManifestLink *links = cache->slots;
    UInt16 mask = (1U << cache->bits) - 1;
    /* Fold the same eleven bits into either table. The 468-byte stride
     * visits every slot, and the 422-byte stride needs few extra probes. */
    UInt16 slot = ((offset * UINT32_C(0x572287a9)) >> (32 - MANIFEST_MAX_BITS)) & mask;
    for (UInt16 i = 1; i < 4 && links[slot].offset && links[slot].offset != offset; ++i)
        slot = (slot + 1) & mask;
    return &links[slot];
}

/* On-card offsets are even. Use the low bit only in the RAM cache for
 * records proven to have a newer entry with the same exact spelling. */
#define LINK_SUPERSEDED 1UL

/* The append-only manifest keeps earlier links stable. Remember validated
 * links so unrelated names in the same bucket don't require a VFS read.
 * Historical queries must also see superseded entries, since a peer can
 * request an earlier advertised file or update an installed revision. */
static Boolean ReadLink(Manifest *manifest, UInt32 offset, UInt32 pathHash,
                        ManifestEntry *entry, UInt32 *older, Boolean *possible, Boolean history)
{
    if (offset >= manifest->end || manifest->end - offset < sizeof(*entry)) return false;
    ManifestLink *cached = LinkSlot(manifest, offset);
    if (cached && cached->offset == offset &&
        (cached->pathHash != pathHash || (!history && (cached->older & LINK_SUPERSEDED)))) {
        *older = cached->older & ~LINK_SUPERSEDED;
        *possible = false;
        return true;
    }
    if (!ReadEntry(manifest->file, offset, entry) || entry->older >= offset ||
        entry->blocks > (manifest->end - offset - sizeof(*entry)) / sizeof(BepBlock))
        return false;
    *older = entry->older;
    UInt32 hash = PathHash(entry->file.name);
    *possible = hash == pathHash;
    if (cached && cached->offset != offset) *cached = (ManifestLink){offset, *older, hash};
    return true;
}

static Boolean ValidCheckpoint(const ManifestCheckpoint *checkpoint, UInt32 size,
                               uint64_t indexId, uint64_t maxSequence)
{
    return checkpoint->format == 'PSI4' && checkpoint->checksum == HeaderChecksum(checkpoint) &&
        checkpoint->indexId == indexId && checkpoint->sequence &&
        checkpoint->sequence <= maxSequence && checkpoint->end >= START_OFFSET &&
        checkpoint->end <= size && checkpoint->end <= MAX_OFFSET;
}

Boolean manifest_open(Manifest *manifest, FileRef file, uint64_t indexId, uint64_t maxSequence,
                      uint64_t *sequence, UInt32 *entries, ManifestLinks *links)
{
    MemSet(manifest, sizeof(*manifest), 0);
    manifest->file = file;
    manifest->links = links;
    manifest->end = START_OFFSET;
    manifest->next = START_OFFSET;
    ManifestCheckpoint checkpoint[2];
    UInt32 size;
    if (VFSFileSize(file, &size) != errNone) return false;
    *sequence = 0;
    *entries = 0;
    if (indexId && size >= START_OFFSET) {
        /* A failed SD read is not evidence of a corrupt index. Leave the
         * checkpoint and all entries intact so the next open can retry. */
        if (!ReadAt(file, 0, checkpoint, sizeof(checkpoint))) return false;
        Boolean first = ValidCheckpoint(&checkpoint[0], size, indexId, maxSequence);
        Boolean second = ValidCheckpoint(&checkpoint[1], size, indexId, maxSequence);
        const ManifestCheckpoint *saved = !second ||
            (first && checkpoint[0].sequence >= checkpoint[1].sequence) ? &checkpoint[0] : &checkpoint[1];
        manifest->checkpointSlot = saved == &checkpoint[0] ? 1 : 0;
        if (!first && !second) goto reset;
        /* Read adjacent headers together. Large block lists are skipped on
         * refill. Allocation is temporary and optional, including on upload. */
        enum { batchSize = 8192 };
        ManifestEntry single;
        UInt8 *batch = saved->end - START_OFFSET >= 4 * sizeof(single) ?
            MemPtrNew(batchSize) : NULL;
        /* Estimate third and later revisions across batches. Collisions
         * can only request an unnecessary exact pass, never drop a record. */
        UInt8 seen[1024];
        MemSet(seen, sizeof(seen), 0);
        UInt32 base = 0, limit = 0;
        UInt32 offset = START_OFFSET;
        uint64_t previous = 0;
        while (offset < saved->end) {
            if (saved->end - offset < sizeof(single)) break;
            if (offset + sizeof(single) > limit) {
                base = offset;
                UInt32 length = batch ? batchSize : sizeof(single);
                if (length > saved->end - base) length = saved->end - base;
                if (!ReadAt(file, base, batch ? (void *)batch : (void *)&single, length)) {
                    if (batch) MemPtrFree(batch);
                    return false;
                }
                limit = base + length;
            }
            ManifestEntry *entry = batch ? (void *)(batch + (offset - base)) : &single;
            if (!ValidEntry(entry) || entry->file.sequence <= previous ||
                entry->file.sequence > saved->sequence ||
                entry->blocks > (saved->end - offset - sizeof(*entry)) / sizeof(BepBlock))
                break;
            if (entry->file.name_valid) {
                UInt32 hash = PathHash(entry->file.name);
                UInt16 bucket = hash & (MANIFEST_BUCKETS - 1);
                if (entry->older != manifest->buckets[bucket]) break;
                UInt8 *cell = &seen[hash >> 22];
                UInt8 bit = 1U << (((hash >> 20) & 3) * 2);
                if (*cell & (bit << 1)) ++manifest->superseded;
                else *cell += bit;
                /* Within a batch, the bucket head has already passed its CRC,
                 * name and link checks. Never hide a mere hash or case match. */
                if (batch && manifest->links && entry->older >= base) {
                    ManifestEntry *prior = (void *)(batch + (entry->older - base));
                    if (!StrCompare(prior->file.name, entry->file.name)) {
                        ManifestLink *link = LinkSlot(manifest, entry->older);
                        if (link->offset == entry->older) link->older |= LINK_SUPERSEDED;
                    }
                }
                manifest->buckets[bucket] = offset;
                ManifestLink *cached = LinkSlot(manifest, offset);
                if (cached) *cached = (ManifestLink){offset, entry->older, hash};
            }
            if (!entry->file.invalid) manifest->replayable = true;
            previous = entry->file.sequence;
            offset += sizeof(*entry) + entry->blocks * sizeof(BepBlock);
            ++*entries;
        }
        if (batch) MemPtrFree(batch);
        if (offset == saved->end && previous == saved->sequence) {
            manifest->end = offset;
            *sequence = saved->sequence;
            return size == offset || VFSFileResize(file, offset) == errNone;
        }
        MemSet(manifest->buckets, sizeof(manifest->buckets), 0);
        *entries = 0;
    }
reset:
    manifest->superseded = 0;
    manifest->replayable = false;
    if (links) MemSet(links->slots, (1UL << links->bits) * sizeof(ManifestLink), 0);
    if (VFSFileResize(file, 0) != errNone) return false;
    manifest->checkpointSlot = 0;
    MemSet(checkpoint, sizeof(checkpoint), 0);
    return WriteAt(manifest, 0, checkpoint, sizeof(checkpoint));
}

Boolean manifest_checkpoint(Manifest *manifest, uint64_t indexId, uint64_t sequence)
{
    ManifestCheckpoint checkpoint;
    MemSet(&checkpoint, sizeof(checkpoint), 0);
    checkpoint.format = 'PSI4';
    checkpoint.end = manifest->end;
    checkpoint.indexId = indexId;
    checkpoint.sequence = sequence;
    checkpoint.checksum = HeaderChecksum(&checkpoint);
    if (!WriteAt(manifest, manifest->checkpointSlot * sizeof(checkpoint), &checkpoint,
            sizeof(checkpoint))) return false;
    manifest->checkpointSlot ^= 1;
    return true;
}

void manifest_discard_checkpoint(Manifest *manifest)
{
    (void)manifest_checkpoint(manifest, 0, 0);
    (void)manifest_checkpoint(manifest, 0, 0);
}

void manifest_begin_file(Manifest *manifest)
{
    manifest->begin = manifest->end;
    manifest->blocks = 0;
    manifest->blocksValid = true;
    manifest->blockEnd = 0;
    manifest->first.size = 0;
    manifest->finalSize = 0;
    sha256_init(&manifest->version);
}

Boolean manifest_add_block(Manifest *manifest, const BepBlock *block)
{
    if (manifest->blocks && manifest->finalSize != manifest->first.size)
        manifest->blocksValid = false;
    if (!block->hash_valid || block->offset != manifest->blockEnd ||
        block->size > BEP_BLOCK_MAX || (manifest->blocks && block->size == 0))
        manifest->blocksValid = false;
    manifest->finalSize = block->size;
    manifest->blockEnd += block->size;
    sha256_update(&manifest->version, block->hash, sizeof(block->hash));

    if (!manifest->blocks) {
        /* The common single-block entry can be published in one write. */
        manifest->first = *block;
    } else if (manifest->blocks == 1) {
        /* Longer lists stream to the card after reserving the header. */
        struct {
            ManifestEntry header;
            BepBlock blocks[2];
        } staged;
        _Static_assert(sizeof(staged) == sizeof(staged.header) + sizeof(staged.blocks),
                       "Staged manifest records must be contiguous");
        MemSet(&staged.header, sizeof(staged.header), 0);
        staged.blocks[0] = manifest->first;
        staged.blocks[1] = *block;
        if (!WriteAt(manifest, manifest->end, &staged, sizeof(staged))) return false;
        manifest->end += sizeof(staged);
    } else {
        if (!WriteAt(manifest, manifest->end, block, sizeof(*block))) return false;
        manifest->end += sizeof(*block);
    }
    ++manifest->blocks;
    return true;
}

Boolean manifest_end_file(Manifest *manifest, const BepFile *file)
{
    struct {
        ManifestEntry header;
        BepBlock first;
    } staged;
    ManifestEntry *entry = &staged.header;
    MemSet(entry, sizeof(*entry), 0);
    entry->file = *file;
    entry->blocks = manifest->blocks;
    entry->usable = file->name_valid && storage_path_valid(file->name);
    if (!file->deleted && !file->invalid && file->type == BEP_REGULAR &&
        (file->size > MAX_OFFSET || file->size != manifest->blockEnd ||
         !manifest->blocks || !manifest->blocksValid ||
         (file->size > 0 && (manifest->first.size > file->block_size ||
                           manifest->finalSize > manifest->first.size)) ||
         (manifest->blocks > 1 && manifest->first.size != file->block_size)))
        entry->usable = false;

    sha256_final(&manifest->version, entry->version);
    UInt32 hash = file->name_valid ? PathHash(file->name) : 0;
    UInt16 bucket = hash & (MANIFEST_BUCKETS - 1);
    if (file->name_valid) entry->older = manifest->buckets[bucket];
    entry->checksum = Crc16CalcBlock(entry, offsetof(ManifestEntry, checksum), 0);
    UInt16 length = sizeof(*entry);
    if (manifest->blocks == 1) {
        staged.first = manifest->first;
        length += sizeof(staged.first);
    }
    if (!WriteAt(manifest, manifest->begin, &staged, length)) return false;
    if (manifest->blocks <= 1) manifest->end += length;
    if (file->name_valid) {
        manifest->buckets[bucket] = manifest->begin;
        ManifestLink *cached = LinkSlot(manifest, manifest->begin);
        if (cached) *cached = (ManifestLink){manifest->begin, entry->older, hash};
    }
    if (!file->invalid) manifest->replayable = true;
    return true;
}

/* An older spelling in the append log is harmless once a later record
 * supersedes it. Only rescan the newer links on a potential case collision. */
static ManifestResult AliasStatus(Manifest *manifest, UInt32 hash, UInt32 offset,
                                  ManifestEntry *alias)
{
    UInt32 link = manifest->buckets[hash & (MANIFEST_BUCKETS - 1)];
    Char name[BEP_PATH_MAX + 1];
    StrCopy(name, alias->file.name);
    while (link > offset) {
        Boolean possible;
        if (!ReadLink(manifest, link, hash, alias, &link, &possible, false)) return manifestIo;
        if (possible && !StrCompare(alias->file.name, name)) return manifestSkip;
    }
    return manifestCollision;
}

ManifestResult manifest_next(Manifest *manifest, ManifestEntry *entry)
{
    if (manifest->next == manifest->end) return manifestDone;
    manifest->current = manifest->next;
    if (manifest->current >= manifest->end ||
        manifest->end - manifest->current < sizeof(*entry) ||
        !ReadEntry(manifest->file, manifest->current, entry) ||
        entry->blocks > (manifest->end - manifest->current - sizeof(*entry)) / sizeof(BepBlock))
        return manifestIo;

    manifest->next += sizeof(*entry) + entry->blocks * sizeof(BepBlock);
    if (!entry->file.name_valid) return manifestFile;
    ManifestLink *cached = LinkSlot(manifest, manifest->current);
    if (cached && cached->offset == manifest->current && (cached->older & LINK_SUPERSEDED))
        return manifestSkip;

    ManifestEntry probe;
    UInt32 pathHash = PathHash(entry->file.name);
    UInt32 link = manifest->buckets[pathHash & (MANIFEST_BUCKETS - 1)];
    while (link) {
        UInt32 older;
        Boolean possible;
        if (link == manifest->current) {
            if (entry->older >= link) return manifestIo;
            link = entry->older;
            continue;
        }
        if (!ReadLink(manifest, link, pathHash, &probe, &older, &possible, false))
            return manifestIo;
        if (possible && SamePath(entry->file.name, probe.file.name)) {
            if (StrCompare(entry->file.name, probe.file.name) == 0) {
                if (link > manifest->current) return manifestSkip;
            } else if (!probe.file.deleted && !probe.file.invalid) {
                ManifestResult status = AliasStatus(manifest, pathHash, link, &probe);
                if (status != manifestSkip) return status;
            }
        }
        link = older;
    }
    return manifestFile;
}

void manifest_rewind(Manifest *manifest)
{
    manifest->next = START_OFFSET;
}

Boolean manifest_block(const Manifest *manifest, UInt32 index, BepBlock *block)
{
    return ReadAt(manifest->file, manifest->current + sizeof(ManifestEntry) +
        index * sizeof(*block), block, sizeof(*block));
}

/* A peer may have sent several revisions since we installed this file. Match
 * the catalog's ordered block digest, not just the most recent path. Never
 * change the cursor used to fetch and advertise the incoming revision. */
void manifest_previous_blocks(Manifest *manifest, const ManifestEntry *entry,
                              const PalmStorage *store, ManifestBlocks *previous)
{
    previous->count = 0;
    if (store->originalCheck != checkPrefix || !entry->older) return;
    UInt32 hash = PathHash(entry->file.name);
    UInt32 offset = entry->older;
    while (offset) {
        ManifestEntry prior;
        UInt32 older;
        Boolean possible;
        if (!ReadLink(manifest, offset, hash, &prior, &older, &possible, true)) return;
        if (possible && prior.usable && prior.file.type == BEP_REGULAR &&
            !prior.file.deleted && !prior.file.invalid && !prior.file.encrypted &&
            prior.file.size == store->previousSize &&
            StrCompare(prior.file.name, entry->file.name) == 0 &&
            MemCmp(prior.version, store->previousVersion, sizeof(prior.version)) == 0) {
            previous->start = offset + sizeof(prior);
            previous->count = prior.blocks;
            return;
        }
        offset = older;
    }
}

Boolean manifest_block_differs(const Manifest *manifest, const ManifestBlocks *previous,
                               UInt32 index, const BepBlock *block)
{
    BepBlock prior;
    return index < previous->count &&
        ReadAt(manifest->file, previous->start + index * sizeof(prior), &prior, sizeof(prior)) &&
        prior.hash_valid && prior.offset == block->offset && prior.size == block->size &&
        MemCmp(prior.hash, block->hash, sizeof(prior.hash)) != 0;
}

/* Unlike a speculative skip, a patch must account for every unchanged
 * block. Bind BOTH lists back to their saved digests and require identical
 * geometry. Bound the optional preflight work on the Palm event loop. */
StorageResult manifest_plan_patch(const Manifest *manifest, const ManifestEntry *entry,
                                  const ManifestBlocks *previous, PalmStorage *store)
{
    if (!store->writableOriginal || !previous->count || previous->count != entry->blocks ||
        entry->blocks > 256 || !entry->file.block_size) return storageOk;
    StoragePatchPlan plan = {.size = store->size, .blockSize = entry->file.block_size};
    Sha256 oldList, newList;
    sha256_init(&oldList);
    sha256_init(&newList);
    /* Alternate between ordered chunks, avoiding two seeks per block. */
    enum { batchSize = 8 };
    BepBlock prior[batchSize], incoming[batchSize];
    UInt32 at = 0;
    for (UInt32 i = 0; i < entry->blocks; ++i) {
        UInt16 slot = i % batchSize;
        if (!slot) {
            UInt32 count = entry->blocks - i;
            if (count > batchSize) count = batchSize;
            UInt32 offset = i * sizeof(BepBlock);
            UInt32 length = count * sizeof(BepBlock);
            if (!ReadAt(manifest->file, previous->start + offset, prior, length) ||
                !ReadAt(manifest->file, manifest->current + sizeof(*entry) + offset, incoming, length))
                return storageOk;
        }
        BepBlock *old = &prior[slot], *next = &incoming[slot];
        UInt32 size = plan.size - at;
        if (size > plan.blockSize) size = plan.blockSize;
        if (!size || !old->hash_valid || !next->hash_valid ||
            old->offset != at || next->offset != at || old->size != size || next->size != size)
            return storageOk;
        palm_sha256_update(&store->nativeHash, &oldList, old->hash, sizeof(old->hash));
        palm_sha256_update(&store->nativeHash, &newList, next->hash, sizeof(next->hash));
        if (MemCmp(old->hash, next->hash, sizeof(old->hash))) {
            plan.bytes += size;
            if (plan.count == STORAGE_PATCH_BLOCKS || plan.bytes > (plan.size - 1) / 3)
                return storageOk;
            plan.offsets[plan.count++] = at;
        }
        at += size;
    }
    UInt8 digest[32];
    palm_sha256_final(&store->nativeHash, &oldList, digest);
    if (!plan.count || at != plan.size || MemCmp(digest, store->previousVersion, 32)) return storageOk;
    palm_sha256_final(&store->nativeHash, &newList, digest);
    if (MemCmp(digest, store->version, 32)) return storageOk;
    return storage_patch_begin(store, &plan);
}

static Boolean FindEntry(Manifest *manifest, const Char *path, ManifestEntry *entry,
                         Boolean *found, uint64_t advertised)
{
    UInt32 pathHash = PathHash(path);
    UInt32 offset = manifest->buckets[pathHash & (MANIFEST_BUCKETS - 1)];
    *found = false;
    while (offset) {
        ManifestEntry candidate;
        UInt32 older;
        Boolean possible;
        if (!ReadLink(manifest, offset, pathHash, &candidate, &older, &possible, advertised != 0))
            return false;
        if (possible && SamePath(candidate.file.name, path)) {
            if (StrCompare(candidate.file.name, path) == 0) {
                if (!*found && (!advertised || candidate.advertised == advertised)) {
                    *found = true;
                    manifest->current = offset;
                    *entry = candidate;
                }
            } else if (!candidate.file.deleted && !candidate.file.invalid &&
                       AliasStatus(manifest, pathHash, offset, &candidate) != manifestSkip) {
                return false;
            }
        }
        offset = older;
    }
    return true;
}

Boolean manifest_find_checked(Manifest *manifest, const Char *path, ManifestEntry *entry,
                              Boolean *found)
{
    return FindEntry(manifest, path, entry, found, 0);
}

Boolean manifest_find_advertised(Manifest *manifest, const Char *path, ManifestEntry *entry,
                                 uint64_t indexId)
{
    Boolean found;
    return indexId && FindEntry(manifest, path, entry, &found, indexId) && found;
}

Boolean manifest_advertise(Manifest *manifest, uint64_t indexId)
{
    return WriteAt(manifest, manifest->current + offsetof(ManifestEntry, advertised),
        &indexId, sizeof(indexId));
}
