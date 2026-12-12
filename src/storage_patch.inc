/* Included by storage.c so recovery and normal publication share the same
 * private catalog, path and journal operations. No persistent pointer or
 * manifest is needed to finish a committed patch after a reset.
 *
 * J0 only: the installed file is intact, or publication is complete.
 * J0 + PATCH J1: PSYNC.NEW contains a fixed plan, packed undo bytes and
 * packed replacement bytes. J1 binds their SHA-256 and the target version.
 * Keep both files until readback and the catalog update have succeeded.
 */
typedef struct StoragePatch {
    StoragePatchPlan plan;
    Sha256 block, list;
    UInt8 payloadDigest[32];
    UInt32 range, remaining, position, prefixBytes;
    enum { patchPacking, patchChecking, patchApplying, patchVerifying, patchInterrupted } phase;
} StoragePatch;

_Static_assert(sizeof(StoragePatchPlan) == 52, "Patch header layout changed");

static void release_patch(PalmStorage *store)
{
    if (store->patch) MemPtrFree(store->patch);
    store->patch = NULL;
}

static UInt32 patch_length(const StoragePatchPlan *plan, UInt32 offset)
{
    UInt32 left = plan->size - offset;
    return left < plan->blockSize ? left : plan->blockSize;
}

static Boolean valid_patch(const StoragePatchPlan *plan)
{
    /* A cold open must be able to finish recovery without an event loop. */
    if (!plan->size || plan->size > 32UL * 1024 * 1024 || !plan->blockSize ||
        !plan->count || plan->count > STORAGE_PATCH_BLOCKS ||
        plan->catalogEnd > FILE_SIZE_MAX - sizeof(CatalogRow) ||
        plan->catalogEnd % sizeof(CatalogRow)) return false;
    UInt32 bytes = 0;
    for (UInt16 i = 0; i < plan->count; ++i) {
        UInt32 offset = plan->offsets[i];
        if (offset >= plan->size || offset % plan->blockSize ||
            (i && offset <= plan->offsets[i - 1])) return false;
        bytes += patch_length(plan, offset);
    }
    return bytes == plan->bytes && bytes <= (plan->size - 1) / 3;
}

/* Split sequential reads only at the edges of selected ranges. */
static Boolean patch_slice(StoragePatch *patch, UInt32 at, UInt16 *count)
{
    const StoragePatchPlan *plan = &patch->plan;
    while (patch->range < plan->count) {
        UInt32 start = plan->offsets[patch->range];
        UInt32 end = start + patch_length(plan, start);
        if (at < end) {
            UInt32 left = (at < start ? start : end) - at;
            if (*count > left) *count = (UInt16)left;
            return at >= start;
        }
        ++patch->range;
    }
    return false;
}

StorageResult storage_patch_begin(PalmStorage *store, StoragePatchPlan *plan)
{
    if (store->originalCheck != checkPrefix || store->versioning != VERSIONING_OFF ||
        !store->writableOriginal || !store->previous || !store->file || store->patch ||
        store->previousOffset || store->written || plan->size != store->size ||
        plan->size != store->previousSize || !valid_patch(plan)) return storageOk;
    Char bucket[INTERNAL_PATH_SIZE];
    FileRef file;
    catalog_path(store, bucket, catalog_bucket(store, store->path));
    if (VFSFileOpen(store->volume, bucket, vfsModeRead, &file)) return storageOk;
    if (finish_handle(file, VFSFileSize(file, &plan->catalogEnd))) return storageOk;
    plan->catalogEnd -= plan->catalogEnd % sizeof(CatalogRow);
    if (plan->catalogEnd > FILE_SIZE_MAX - sizeof(CatalogRow)) return storageOk;
    StoragePatch *patch = MemPtrNew(sizeof(*patch));
    if (!patch) return storageOk;
    MemSet(patch, sizeof(*patch), 0);
    store->patch = patch;
    patch->plan = *plan;
    Err error = write_exact(store->file, plan, sizeof(*plan));
    if (error) return from_vfs(error);
    sha256_update(&store->digest, plan, sizeof(*plan));
    sha256_init(&patch->block);
    store->originalCheck = checkOriginal;
    return storageChecking;
}

/* On retry there can be a short or torn row at the recorded append point,
 * or a complete row from before a reset. Never truncate a different valid
 * record, and never require space for a second copy of the committed row. */
static Err patch_catalog(PalmStorage *store, const CatalogRecord *installed)
{
    Char path[INTERNAL_PATH_SIZE];
    UInt32 end = store->patch->plan.catalogEnd, size;
    FileRef file;
    catalog_path(store, path, catalog_bucket(store, installed->path));
    Err error = VFSFileOpen(store->volume, path, vfsModeReadWrite, &file);
    if (error) return error;
    error = VFSFileSize(file, &size);
    if (!error && (size < end || size > end + sizeof(CatalogRow))) error = vfsErrBadData;
    if (!error && size == end + sizeof(CatalogRow)) {
        CatalogRow row;
        UInt8 hash[32];
        error = VFSFileSeek(file, vfsOriginBeginning, (Int32)end);
        if (!error) error = read_exact(file, &row, sizeof(row));
        if (!error) {
            palm_sha256_digest(&store->nativeHash, &row.item, sizeof(row.item), hash);
            if (digest_equal(hash, row.hash))
                return finish_handle(file, bytes_equal(&row.item, installed, sizeof(*installed)) ?
                                     errNone : vfsErrBadData);
            error = VFSFileResize(file, end);
        }
    }
    error = finish_handle(file, error);
    return error ? error : catalog_append(store, installed);
}

static void patch_paths(const PalmStorage *store, Char *final, Char *temporary)
{
    full_path(store, final, store->path);
    sibling_path(temporary, final, TEMP_NAME);
}

static Err patch_open_payload(PalmStorage *store, Boolean recovering)
{
    Char final[FULL_PATH_SIZE], temporary[FULL_PATH_SIZE];
    patch_paths(store, final, temporary);
    StoragePatch *patch = store->patch;
    StoragePatchPlan header;
    UInt32 size;
    Err error = VFSFileOpen(store->volume, temporary, vfsModeRead | vfsModeExclusive, &store->file);
    if (!error) error = VFSFileSize(store->file, &size);
    if (!error) error = read_exact(store->file, &header, sizeof(header));
    if (error) return error;
    if (!valid_patch(&header) || size != sizeof(header) + 2 * header.bytes ||
        (!recovering && !bytes_equal(&patch->plan, &header, sizeof(header)))) return vfsErrBadData;
    patch->plan = header;
    sha256_init(&store->digest);
    sha256_update(&store->digest, &header, sizeof(header));
    patch->remaining = 2 * header.bytes;
    patch->phase = patchChecking;
    return errNone;
}

static Err patch_read(PalmStorage *store, FileRef file, UInt8 *buffer, UInt16 count)
{
    Err error = read_exact(file, buffer, count);
#ifdef PALMSYNCTHING_BENCHMARK
    if (!error) store->patchReadBytes += count;
#endif
    return error;
}

static Err check_payload_slice(PalmStorage *store, UInt8 *buffer, UInt16 capacity)
{
    StoragePatch *patch = store->patch;
    UInt16 count = patch->remaining < capacity ? (UInt16)patch->remaining : capacity;
    Err error = patch_read(store, store->file, buffer, count);
    if (error) return error;
    palm_sha256_update(&store->nativeHash, &store->digest, buffer, count);
    patch->remaining -= count;
    if (!patch->remaining) {
        UInt8 digest[32];
        palm_sha256_final(&store->nativeHash, &store->digest, digest);
        if (!digest_equal(digest, patch->payloadDigest)) return vfsErrBadData;
    }
    return errNone;
}

static StorageResult start_apply(PalmStorage *store)
{
    StoragePatch *patch = store->patch;
    patch->range = 0;
    if (VFSFileSeek(store->file, vfsOriginBeginning, sizeof(patch->plan) + patch->plan.bytes))
        return storageRecoveryNeeded;
    patch->phase = patchApplying;
    return storageChecking;
}

static StorageResult start_readback(PalmStorage *store)
{
    StoragePatch *patch = store->patch;
    /* Close the modified file before verifying the bytes visible on reopen. */
    Err error = VFSFileClose(store->previous);
    store->previous = vfsInvalidFileRef;
    error = finish_handle(store->file, error);
    store->file = vfsInvalidFileRef;
    UInt32 size;
    if (error || storage_open_local(store, store->path, &store->previous) != storageOk ||
        VFSFileSize(store->previous, &size) || size != patch->plan.size) return storageRecoveryNeeded;
    /* Normal updates can resume the whole-file hash at the first change.
     * Recovery has no in-memory snapshot and starts at byte zero. */
    if (patch->prefixBytes) store->digest = patch->list;
    else sha256_init(&store->digest);
    sha256_init(&patch->list);
    patch->phase = patchVerifying;
    return storageChecking;
}

static StorageResult apply_slice(PalmStorage *store, UInt8 *buffer, UInt16 capacity)
{
    StoragePatch *patch = store->patch;
    /* Never resume an uncertain write from a stale cursor during close. */
    patch->phase = patchInterrupted;
    if (!patch->remaining) {
        UInt32 offset = patch->plan.offsets[patch->range++];
        if (VFSFileSeek(store->previous, vfsOriginBeginning, (Int32)offset)) return storageRecoveryNeeded;
        patch->remaining = patch_length(&patch->plan, offset);
    }
    UInt16 count = patch->remaining < capacity ? (UInt16)patch->remaining : capacity;
    if (patch_read(store, store->file, buffer, count) || write_exact(store->previous, buffer, count))
        return storageRecoveryNeeded;
#ifdef PALMSYNCTHING_BENCHMARK
    store->inplaceBytes += count;
#endif
    patch->remaining -= count;
    if (!patch->remaining && patch->range == patch->plan.count) return start_readback(store);
    patch->phase = patchApplying;
    return storageChecking;
}

/* An orderly app exit can close the job without another event-loop slice.
 * Finish outstanding committed writes locally. J1 protects any remaining
 * verification or a write failure until the next open. */
static void drain_patch(PalmStorage *store)
{
    UInt8 buffer[4096];
    while (store->patch && store->patch->phase == patchApplying)
        if (apply_slice(store, buffer, sizeof(buffer)) != storageChecking) break;
}

static StorageResult verify_patch_slice(PalmStorage *store, UInt8 *buffer, UInt16 capacity)
{
    StoragePatch *patch = store->patch;
    if (!patch->remaining) {
        patch->remaining = patch_length(&patch->plan, patch->position);
        sha256_init(&patch->block);
    }
    UInt16 count = patch->remaining < capacity ? (UInt16)patch->remaining : capacity;
    if (patch_read(store, store->previous, buffer, count)) return storageRecoveryNeeded;
    /* Always hash every installed block, including the unchanged prefix.
     * The full ordered list must match before we publish the file digest. */
    if (patch->position < patch->prefixBytes) {
        palm_sha256_update(&store->nativeHash, &patch->block, buffer, count);
#ifdef PALMSYNCTHING_BENCHMARK
        store->patchPrefixBytes += count;
#endif
    } else if (patch->position < patch->plan.blockSize) {
        /* Without a snapshot, the first block shares the file state. */
        palm_sha256_update(&store->nativeHash, &store->digest, buffer, count);
        if (count == patch->remaining) patch->block = store->digest;
    } else {
        palm_sha256_update_pair(&store->nativeHash, &store->digest, &patch->block, buffer, count);
    }
    patch->position += count;
    patch->remaining -= count;
    if (patch->remaining) return storageChecking;
    UInt8 hash[32];
    palm_sha256_final(&store->nativeHash, &patch->block, hash);
    palm_sha256_update(&store->nativeHash, &patch->list, hash, sizeof(hash));
    if (patch->position < patch->plan.size) return storageChecking;
    palm_sha256_final(&store->nativeHash, &patch->list, hash);
    if (!digest_equal(hash, store->version)) return storageRecoveryNeeded;

    CatalogRecord record;
    MemSet(&record, sizeof(record), 0);
    StrCopy(record.path, store->path);
    MemMove(record.baseline.version, store->version, sizeof(store->version));
    palm_sha256_final(&store->nativeHash, &store->digest, record.baseline.digest);
    Err error = VFSFileClose(store->previous);
    store->previous = vfsInvalidFileRef;
    if (!error) error = patch_catalog(store, &record);
    /* Delete the commit marker FIRST. If power fails after this point,
     * normal J0 recovery can discard the payload without replaying it. */
    Char final[FULL_PATH_SIZE], path[FULL_PATH_SIZE];
    journal_path(store, path, JOURNAL_B);
    if (!error) error = VFSFileDelete(store->volume, path);
    patch_paths(store, final, path);
    if (!error) error = remove_owned(store->volume, path);
    journal_path(store, path, JOURNAL_A);
    if (!error) error = remove_owned(store->volume, path);
    if (error) return storageRecoveryNeeded;
    journal_cleared(store);
    release_patch(store);
    store->path[0] = 0;
    return storageOk;
}

StorageResult storage_patch_finish_step(PalmStorage *store, UInt8 *buffer, UInt16 capacity)
{
    StoragePatch *patch = store->patch;
    if (!patch || !capacity || !store->volume) return storageIo;
    if (patch->phase == patchInterrupted) return storageRecoveryNeeded;
    StorageResult result;
    if (patch->phase == patchApplying) {
        PROFILE_STORAGE(store, patchApplyTicks, result = apply_slice(store, buffer, capacity));
        return result;
    }
    if (patch->phase == patchVerifying) {
        PROFILE_STORAGE(store, patchVerifyTicks, result = verify_patch_slice(store, buffer, capacity));
        return result;
    }
    if (patch->phase == patchPacking) {
        if (store->originalCheck != checkDone || store->written != store->size ||
            patch->remaining || patch->range != patch->plan.count) return storageIo;
        palm_sha256_final(&store->nativeHash, &store->digest, patch->payloadDigest);
        Err error = VFSFileClose(store->file);
        store->file = vfsInvalidFileRef;
        if (!error) error = patch_open_payload(store, false);
        if (error) return from_vfs(error);
    }
    Err error;
    PROFILE_STORAGE(store, patchCheckTicks, error = check_payload_slice(store, buffer, capacity));
    if (error) return from_vfs(error);
    if (patch->remaining) return storageChecking;

    JournalRecord record;
    MemSet(&record, sizeof(record), 0);
    StrCopy(record.installed.path, store->path);
    MemMove(record.installed.baseline.version, store->version, 32);
    MemMove(record.installed.baseline.digest, patch->payloadDigest, 32);
    MemMove(record.previousDigest, store->previousDigest, 32);
    record.replacing = true;
    record.stage = JOURNAL_PATCH;
    /* A failed rename can have reached the card. From here on only
     * recovery may discard the payload, even on cancellation/unmount. */
    store->stageStarted = store->ownsTemporary = false;
    if (write_journal(store, JOURNAL_B, &record)) return storageRecoveryNeeded;
    return start_apply(store);
}

/* The device may have stopped inside any VFS write, including a replay.
 * Reconstruct the entire old digest from the untouched bytes and the undo
 * log. Within a touched range only an old or a new byte is safe to replay.
 * Do not overwrite unrelated edits made while the card was out. */
static Boolean patch_matches_original(PalmStorage *store, Boolean *complete)
{
    StoragePatch *patch = store->patch;
    UInt8 actual[1024], old[1024], next[1024], digest[32];
    UInt32 at = 0, packed = sizeof(patch->plan);
    *complete = true;
    sha256_init(&store->digest);
    while (at < patch->plan.size) {
        UInt32 left = patch->plan.size - at;
        UInt16 count = left < sizeof(actual) ? (UInt16)left : sizeof(actual);
        Boolean changed = patch_slice(patch, at, &count);
        if (read_exact(store->previous, actual, count)) return false;
        if (changed) {
            if (VFSFileSeek(store->file, vfsOriginBeginning, (Int32)packed) ||
                read_exact(store->file, old, count) ||
                VFSFileSeek(store->file, vfsOriginBeginning, (Int32)(packed + patch->plan.bytes)) ||
                read_exact(store->file, next, count)) return false;
            for (UInt16 i = 0; i < count; ++i) {
                if (actual[i] == next[i]) continue;
                if (actual[i] != old[i]) return false;
                *complete = false;
            }
            packed += count;
        }
        palm_sha256_update(&store->nativeHash, &store->digest, changed ? old : actual, count);
        at += count;
    }
    palm_sha256_final(&store->nativeHash, &store->digest, digest);
    return digest_equal(digest, store->previousDigest);
}

static StorageResult recover_patch(PalmStorage *store, const JournalRecord *record)
{
    JournalRecord start;
    Char final[FULL_PATH_SIZE];
    UInt32 attributes, size;
    Boolean exists;
    if (!record->replacing || read_journal(store, JOURNAL_A, &start) ||
        !start.replacing || start.stage != JOURNAL_STARTED ||
        StrCompare(start.installed.path, record->installed.path) ||
        !digest_equal(start.installed.baseline.version, record->installed.baseline.version) ||
        !digest_equal(start.previousDigest, record->previousDigest)) return storageRecoveryNeeded;
    full_path(store, final, record->installed.path);
    if (check_directories(store, final, false, false) != storageOk ||
        exact_existing(store, store->volume, final, &attributes, &exists) != storageOk ||
        !exists || (attributes & vfsFileAttrDirectory)) return storageRecoveryNeeded;

    /* storage_open closes all handles and frees scratch on every failure.
     * stageStarted stays false, so abort cannot remove a live journal. */
    StoragePatch *patch = MemPtrNew(sizeof(*patch));
    if (!patch) return storageRecoveryNeeded;
    MemSet(patch, sizeof(*patch), 0);
    store->patch = patch;
    StrCopy(store->path, record->installed.path);
    MemMove(store->version, record->installed.baseline.version, 32);
    MemMove(store->previousDigest, record->previousDigest, 32);
    MemMove(patch->payloadDigest, record->installed.baseline.digest, 32);
    if (patch_open_payload(store, true) ||
        VFSFileOpen(store->volume, final, vfsModeReadWrite, &store->previous) ||
        VFSFileSize(store->previous, &size) || size != patch->plan.size)
        return storageRecoveryNeeded;

    UInt8 buffer[4096];
    while (patch->remaining)
        if (check_payload_slice(store, buffer, sizeof(buffer))) return storageRecoveryNeeded;
    Boolean complete;
    if (!patch_matches_original(store, &complete)) return storageRecoveryNeeded;
    StorageResult result = complete ? start_readback(store) : start_apply(store);
    while (result == storageChecking)
        result = storage_patch_finish_step(store, buffer, sizeof(buffer));
    return result;
}
