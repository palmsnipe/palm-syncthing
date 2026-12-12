/* The staged metadata is disposable until J1 is published. Restrict the
 * destination to a fixed internal name, never a user file. */
#define META_NEW "PSYNC.MET"
#define META_OLD "PSYNC.MBA"

static Boolean metadata_name(const Char *suffix)
{
    static const Char hex[] = "0123456789ABCDEF";
    return !StrCompare(suffix, "IDX") || !StrCompare(suffix, "LOC") ||
        (StrLen(suffix) == 3 && suffix[0] == 'C' &&
         StrChr(hex, suffix[1]) && StrChr(hex, suffix[2]));
}

static void metadata_path(const PalmStorage *store, Char *path, const Char *suffix)
{
    full_path(store, path, INTERNAL_PREFIX);
    StrCat(path, suffix);
}

static Boolean metadata_matches(PalmStorage *store, const Char *path, const UInt8 *expected)
{
    FileRef file;
    UInt8 digest[32];
    if (VFSFileOpen(store->volume, path, vfsModeRead | vfsModeExclusive, &file)) return false;
    StorageResult status = hash_handle(store, file, digest);
    return !VFSFileClose(file) && status == storageOk && digest_equal(expected, digest);
}

static StorageResult recover_compaction(PalmStorage *store, const JournalRecord *record)
{
    Char final[INTERNAL_PATH_SIZE], old[INTERNAL_PATH_SIZE], temporary[INTERNAL_PATH_SIZE];
    if (!metadata_name(record->installed.path)) return storageRecoveryNeeded;
    metadata_path(store, final, record->installed.path);
    full_path(store, old, META_OLD);
    full_path(store, temporary, META_NEW);
    Err backup = ensure_absent(store->volume, old);
    Err current = ensure_absent(store->volume, final);
    if (backup == vfsErrFileAlreadyExists) {
        if (current == errNone) {
            /* Interrupted between renames. Restore the original. */
            if (VFSFileRename(store->volume, old, base_name(final))) return storageRecoveryNeeded;
        } else if (current != vfsErrFileAlreadyExists ||
                   !metadata_matches(store, final, record->installed.baseline.digest) ||
                   remove_owned(store->volume, old)) return storageRecoveryNeeded;
    } else if (backup || current != vfsErrFileAlreadyExists) {
        return storageRecoveryNeeded;
    }
    if (remove_owned(store->volume, temporary) || clear_journal(store)) return storageRecoveryNeeded;
    return storageOk;
}

FileRef storage_compact_begin(PalmStorage *store)
{
    Char path[INTERNAL_PATH_SIZE];
    FileRef file;
    if (store->path[0] || !store->volume || store->patch) return vfsInvalidFileRef;
    full_path(store, path, META_OLD);
    if (ensure_absent(store->volume, path)) return vfsInvalidFileRef;
    full_path(store, path, META_NEW);
    if (VFSFileCreate(store->volume, path)) return vfsInvalidFileRef;
    if (!VFSFileOpen(store->volume, path, vfsModeReadWrite, &file)) return file;
    (void)remove_owned(store->volume, path);
    return vfsInvalidFileRef;
}

/* A failed optional rewrite leaves the original in place. After a marker
 * attempt recovery owns both files even on a rename error. */
static StorageResult publish_metadata(PalmStorage *store, FileRef file, const Char *suffix,
                                      const UInt8 *expected)
{
    Char final[INTERNAL_PATH_SIZE], temporary[INTERNAL_PATH_SIZE], old[INTERNAL_PATH_SIZE];
    full_path(store, temporary, META_NEW);
    if (VFSFileClose(file) || !expected || !metadata_matches(store, temporary, expected))
        return from_vfs(remove_owned(store->volume, temporary));
    JournalRecord record;
    MemSet(&record, sizeof(record), 0);
    record.stage = JOURNAL_COMPACT;
    StrCopy(record.installed.path, suffix);
    MemMove(record.installed.baseline.digest, expected, 32);
    metadata_path(store, final, suffix);
    full_path(store, old, META_OLD);
    if (write_journal(store, JOURNAL_B, &record) ||
        VFSFileRename(store->volume, final, META_OLD))
        return storageRecoveryNeeded;
    Err error = VFSFileRename(store->volume, temporary, base_name(final));
    if (error && (error != vfsErrFileGeneric || ensure_absent(store->volume, temporary) ||
                  !metadata_matches(store, final, expected))) return storageRecoveryNeeded;
    if (remove_owned(store->volume, old) || clear_journal(store)) return storageRecoveryNeeded;
    return storageOk;
}

StorageResult storage_compact_index(PalmStorage *store, FileRef file, Boolean local,
                                    const UInt8 *expected)
{
    return publish_metadata(store, file, local ? "LOC" : "IDX", expected);
}

/* Only fully validated buckets qualify. The list has one baseline per
 * spelling, including successful appends during the scan. Process one
 * bucket per event-loop slice, after directory enumeration. */
StorageResult storage_compact_catalog(PalmStorage *store)
{
    StorageScanCache *cache = store->scanCache;
    if (!cache) return storageOk;
    while (cache->next <= store->catalogMask) {
        UInt16 number = cache->next++;
        UInt16 head = cache->heads[number];
        if (head <= 1 || !(cache->compact[number / 8] & (1U << (number % 8)))) continue;
        /* Successful scan appends can grow a previously small bucket. */
        UInt16 count = 0;
        for (UInt16 link = head; link > 1 && count <= 64; ++count) {
            CachedCatalogRecord *item = (void *)(cache->records + link - 2);
            link = item->older;
        }
        if (count > 64) continue;
        FileRef file = storage_compact_begin(store);
        if (!file) return storageOk;
        Sha256 hash;
        sha256_init(&hash);
        while (head > 1) {
            CachedCatalogRecord *item = (void *)(cache->records + head - 2);
            CatalogRow row;
            MemSet(&row.item, sizeof(row.item), 0);
            StrCopy(row.item.path, item->path);
            row.item.baseline = item->baseline;
            palm_sha256_digest(&store->nativeHash, &row.item, sizeof(row.item), row.hash);
            if (write_exact(file, &row, sizeof(row)))
                return publish_metadata(store, file, NULL, NULL);
            palm_sha256_update(&store->nativeHash, &hash, &row, sizeof(row));
            head = item->older;
        }
        Char path[INTERNAL_PATH_SIZE];
        UInt8 digest[32];
        palm_sha256_final(&store->nativeHash, &hash, digest);
        catalog_path(store, path, number);
        const Char *suffix = base_name(path) + sizeof(INTERNAL_PREFIX) - 1;
        StorageResult result = publish_metadata(store, file, suffix, digest);
        return result == storageOk ? storageChecking : result;
    }
    return storageOk;
}
