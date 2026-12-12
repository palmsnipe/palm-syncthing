/* Use records emitted by actual interrupted transfers, including their
 * checksums. Only the marker location differs on cards from older builds. */
static Boolean copy_marker(UInt16 volume, const Char *from, const Char *to)
{
    UInt8 bytes[sizeof(JournalRecord) + STORAGE_DIGEST_SIZE];
    return !read_fixed(volume, from, bytes, sizeof(bytes)) &&
           !write_new(volume, to, bytes, sizeof(bytes));
}

static UInt16 __attribute__((noinline)) check_legacy_journal(PalmStorage *store,
                                                            const StorageBinding *binding)
{
    UInt16 error = 0, volume = store->volume;
    const Char *start = PROBE_JOURNAL(JOURNAL_A), *ready = PROBE_JOURNAL(JOURNAL_B);
    const Char *legacyStart = PROBE_ROOT(JOURNAL_A), *legacyReady = PROBE_ROOT(JOURNAL_B);
    const Char *file = PROBE_ROOT("journal.txt"), *payload = PROBE_ROOT(TEMP_NAME);
    storage_close(store);
    CHECK(!ensure_absent(volume, legacyReady) &&
          storage_open(store, PROBE_DESTINATION, binding) == storageOk, 330);

    /* A guard without a transaction is harmless. A competing JT must
     * be an exact duplicate before recovery can remove either copy. */
    const Char *temp = PROBE_ROOT(JOURNAL_TEMP);
    CHECK(!write_new(volume, legacyReady, JOURNAL_GUARD, sizeof(JOURNAL_GUARD) - 1) &&
          !write_new(volume, temp, "PSYNCJR0", 8) &&
          storage_open(store, PROBE_DESTINATION, binding) == storageRecoveryNeeded &&
          contents(volume, temp, "PSYNCJR0") && contents(volume, legacyReady, JOURNAL_GUARD), 338);
    CHECK(change_byte(volume, temp, 7, '1') &&
          storage_open(store, PROBE_DESTINATION, binding) == storageOk &&
          !ensure_absent(volume, temp) && !ensure_absent(volume, legacyReady), 339);

    /* Cut power during staging. The old build must see a guard. Without
     * one, even a valid nested marker is not safe to act on. */
    CHECK(begin(store, "journal.txt", "partial", 2) == storageOk && simulate_reset(store) &&
          contents(volume, payload, "partial") && contents(volume, legacyReady, JOURNAL_GUARD), 331);
    CHECK(copy_marker(volume, start, legacyStart) &&
          storage_open(store, PROBE_DESTINATION, binding) == storageRecoveryNeeded &&
          ensure_absent(volume, legacyStart) == vfsErrFileAlreadyExists &&
          contents(volume, legacyReady, JOURNAL_GUARD) && contents(volume, payload, "partial"), 332);
    CHECK(!VFSFileDelete(volume, legacyStart) && !VFSFileDelete(volume, legacyReady) &&
          storage_open(store, PROBE_DESTINATION, binding) == storageRecoveryNeeded &&
          contents(volume, file, "original") && contents(volume, payload, "partial"), 333);
    /* With the conflicting nested marker removed, recover the legacy J0
     * and discard an unfinished root marker write. */
    CHECK(copy_marker(volume, start, legacyStart) && !VFSFileDelete(volume, start) &&
          !write_new(volume, PROBE_ROOT(JOURNAL_TEMP), "torn", 4) &&
          storage_open(store, PROBE_DESTINATION, binding) == storageOk &&
          contents(volume, file, "original") && !ensure_absent(volume, payload) &&
          !ensure_absent(volume, legacyStart) && !ensure_absent(volume, PROBE_ROOT(JOURNAL_TEMP)), 334);

    /* Interrupt between the two payload renames. Legacy J1 recovery must
     * restore the backup even with the new, now empty directory present. */
    CHECK(begin(store, "journal.txt", "replacement", 2) == storageOk &&
          !FtrSet(PROBE_CREATOR, PROBE_FAIL, FAIL_PAYLOAD_INSTALL) &&
          storage_file_finish(store) == storageRecoveryNeeded, 335);
    storage_close(store);
    CHECK(contents(volume, PROBE_ROOT(BACKUP_NAME), "original") &&
          contents(volume, payload, "replacement") && !ensure_absent(volume, file) &&
          contents(volume, legacyReady, JOURNAL_GUARD) && !VFSFileDelete(volume, legacyReady) &&
          copy_marker(volume, start, legacyStart) && copy_marker(volume, ready, legacyReady) &&
          storage_open(store, PROBE_DESTINATION, binding) == storageRecoveryNeeded &&
          contents(volume, PROBE_ROOT(BACKUP_NAME), "original") && contents(volume, payload, "replacement") &&
          !VFSFileDelete(volume, start) && !VFSFileDelete(volume, ready), 336);
    CHECK(storage_open(store, PROBE_DESTINATION, binding) == storageOk &&
          contents(volume, file, "original") && !ensure_absent(volume, PROBE_ROOT(BACKUP_NAME)) &&
          !ensure_absent(volume, payload) && !ensure_absent(volume, legacyStart) &&
          !ensure_absent(volume, legacyReady), 337);
done:
    return error;
}

/* A pre-existing sibling must stop staging before J0 can claim it.
 * The write fault must still be armed when begin returns. */
static Boolean staging_blocked(PalmStorage *store, const Char *name, const Char *sibling)
{
    UInt16 volume = store->volume;
    if (write_new(volume, sibling, "keep", 4) ||
        FtrSet(PROBE_CREATOR, PROBE_FAIL, FAIL_REUSE_WRITE)) return false;
    StorageResult status = begin(store, name, "incoming", 2);
    return !FtrUnregister(PROBE_CREATOR, PROBE_FAIL) && status == storageRecoveryNeeded &&
           !store->rootBackupAbsent && !store->stageStarted && !store->file && !store->previous &&
           !ensure_absent(volume, PROBE_JOURNAL(JOURNAL_A)) &&
           !ensure_absent(volume, PROBE_JOURNAL(JOURNAL_B)) &&
           contents(volume, sibling, "keep") && !VFSFileDelete(volume, sibling);
}

static Boolean publish_root(PalmStorage *store, UInt16 slot)
{
    Char name[] = "slot0.bin";
    name[4] += slot;
    return begin(store, name, "first", 1) == storageOk && !store->rootBackupAbsent &&
           store->journal == journalActive && storage_file_finish(store) == storageOk &&
           store->journal == journalClean && store->rootBackupAbsent;
}

static UInt16 __attribute__((noinline)) check_root_backup(PalmStorage *store,
                                                         const StorageBinding *binding)
{
    UInt16 error = 0, volume = store->volume, slot = 0;
    const Char *fresh = "pending.bin", *nested = "nested/test.bin";
    CHECK(storage_open(store, PROBE_DESTINATION, binding) == storageOk &&
          storage_make_directory(store, "nested") == storageOk, 390);
    for (UInt16 temp = 0; temp < 2; ++temp) {
        const Char *root = temp ? PROBE_ROOT(TEMP_NAME) : PROBE_ROOT(BACKUP_NAME);
        const Char *child = temp ? PROBE_ROOT("nested/" TEMP_NAME) : PROBE_ROOT("nested/" BACKUP_NAME);
        CHECK(!store->rootBackupAbsent && staging_blocked(store, fresh, root), 391 + temp);
        CHECK(publish_root(store, slot++) && staging_blocked(store, nested, child) &&
              !ensure_absent(volume, PROBE_ROOT("nested/test.bin")), 393 + temp);
        CHECK(publish_root(store, slot++) && staging_blocked(store, "slot0.bin", root) &&
              contents(volume, PROBE_ROOT("slot0.bin"), "first"), 395 + temp);
        CHECK(publish_root(store, slot++), 397 + temp);
        if (temp) storage_on_unmount(store, volume);
        else storage_close(store);
        CHECK(!store->rootBackupAbsent &&
              storage_open(store, PROBE_DESTINATION, binding) == storageOk &&
              !store->rootBackupAbsent && staging_blocked(store, fresh, root) &&
              !ensure_absent(volume, PROBE_ROOT("pending.bin")), 399 + temp);
    }
    /* Even consecutive root installs must check NEW. Abort, a nested
     * install and a replacement must all leave the next check enabled. */
    CHECK(publish_root(store, slot++) && staging_blocked(store, fresh, PROBE_ROOT(TEMP_NAME)), 401);
    CHECK(publish_root(store, slot++) && begin(store, fresh, "partial", 1) == storageOk &&
          !store->rootBackupAbsent, 402);
    storage_file_abort(store);
    CHECK(!store->rootBackupAbsent && staging_blocked(store, fresh, PROBE_ROOT(BACKUP_NAME)), 403);
    CHECK(publish_root(store, slot++) && publish_root(store, slot) &&
          begin(store, nested, "nested", 1) == storageOk && storage_file_finish(store) == storageOk &&
          !store->rootBackupAbsent, 404);
    CHECK(begin(store, fresh, "fresh", 1) == storageOk && storage_file_finish(store) == storageOk &&
          store->rootBackupAbsent && begin(store, "slot0.bin", "updated", 2) == storageOk &&
          !store->rootBackupAbsent && storage_file_finish(store) == storageOk &&
          !store->rootBackupAbsent && contents(volume, PROBE_ROOT("slot0.bin"), "updated"), 405);
    CHECK(begin(store, "another.bin", "new", 1) == storageOk &&
          storage_file_finish(store) == storageOk && store->rootBackupAbsent &&
          storage_delete_received(store, fresh) == storageOk && !store->rootBackupAbsent &&
          staging_blocked(store, "after.bin", PROBE_ROOT(BACKUP_NAME)), 406);
done:
    return error;
}

/* Exercise marker postconditions and both sides of the metadata swap on
 * a real VFS volume. Reopen from the card after each interrupted write. */
static UInt16 check_metadata(PalmStorage *store, const StorageBinding *binding)
{
    const Char *name = "journal.txt", *full = "/" PROBE_DESTINATION "/journal.txt";
    UInt16 error = 0, volume = store->volume;
    CHECK(FtrSet(PROBE_CREATOR, PROBE_FAIL, FAIL_JOURNAL_ACK) == errNone &&
          begin(store, name, "original", 1) == storageOk, 300);
    CHECK(FtrSet(PROBE_CREATOR, PROBE_FAIL, FAIL_JOURNAL_ACK) == errNone &&
          storage_file_finish(store) == storageOk && contents(volume, full, "original"), 301);
    error = check_legacy_journal(store, binding);
    if (error) goto done;
    for (UInt16 fault = FAIL_JOURNAL_BEFORE; fault <= FAIL_JOURNAL_WRONG; ++fault) {
        CHECK(begin(store, name, "replacement", 2) == storageOk &&
              FtrSet(PROBE_CREATOR, PROBE_FAIL, fault) == errNone &&
              storage_file_finish(store) == storageRecoveryNeeded, 302 + fault);
        storage_close(store);
        CHECK(contents(volume, full, "original") &&
              contents(volume, "/" PROBE_DESTINATION "/" TEMP_NAME, "replacement"), 303);
        if (fault == FAIL_JOURNAL_WRONG) {
            CHECK(storage_open(store, PROBE_DESTINATION, binding) == storageRecoveryNeeded, 304);
            /* Simulate manual rejection of the corrupt marker. */
            CHECK(VFSFileDelete(volume, PROBE_JOURNAL(JOURNAL_B)) == errNone, 305);
        }
        CHECK(storage_open(store, PROBE_DESTINATION, binding) == storageOk &&
              contents(volume, full, "original") &&
              !ensure_absent(volume, "/" PROBE_DESTINATION "/" TEMP_NAME), 306);
    }

    const Char *history = "history.txt";
    Char path[INTERNAL_PATH_SIZE];
    UInt8 id[32];
    CatalogBaseline latest;
    Boolean found;
    catalog_path(store, path, catalog_bucket(store, history));
    for (UInt16 i = 0; i < 12; ++i) {
        MemSet(id, sizeof(id), i);
        CHECK(storage_track_local(store, history, id, id) == storageOk, 307);
    }
    for (UInt16 fault = FAIL_META_INSTALL; fault <= FAIL_META_CLEAN; ++fault) {
        storage_cache_catalog(store, true);
        /* Force the rebuilt bucket onto a second page. Compaction must
         * follow the encoded link and preserve its latest baseline. */
        CHECK(store->scanCache, 410);
        store->scanCache->used = (STORAGE_SCAN_CACHE_SIZE - sizeof(*store->scanCache)) >> 2;
        CHECK(!catalog_read(store, history, &latest, &found) && found &&
              store->scanCache->pages[1] && (store->scanCache->used >> pageShift) == 1 &&
              digest_equal(latest.version, id), 308);
        CHECK(FtrSet(PROBE_CREATOR, PROBE_FAIL, fault) == errNone &&
              storage_compact_catalog(store) == storageRecoveryNeeded, 309);
        storage_close(store);
        /* A second interruption must leave the original and marker intact. */
        CHECK(!FtrSet(PROBE_CREATOR, PROBE_FAIL,
                      fault == FAIL_META_INSTALL ? FAIL_META_RECOVER : FAIL_META_CLEAN) &&
              storage_open(store, PROBE_DESTINATION, binding) == storageRecoveryNeeded &&
              ensure_absent(volume, "/" PROBE_DESTINATION "/" META_OLD) == vfsErrFileAlreadyExists &&
              ensure_absent(volume, PROBE_JOURNAL(JOURNAL_B)) == vfsErrFileAlreadyExists, 315);
        CHECK(storage_open(store, PROBE_DESTINATION, binding) == storageOk &&
              !catalog_read(store, history, &latest, &found) && found &&
              digest_equal(latest.version, id) && digest_equal(latest.digest, id), 310);
        FileRef file;
        UInt32 size;
        CHECK(!VFSFileOpen(volume, path, vfsModeRead, &file) &&
              !finish_handle(file, VFSFileSize(file, &size)) &&
              size == sizeof(CatalogRow) * (fault == FAIL_META_INSTALL ? 12 : 1), 311);
        CHECK(!ensure_absent(volume, "/" PROBE_DESTINATION "/" META_OLD) &&
              !ensure_absent(volume, "/" PROBE_DESTINATION "/" META_NEW) &&
              !ensure_absent(volume, PROBE_JOURNAL(JOURNAL_B)), 312);
    }
    CHECK(!metadata_name("ID") && !metadata_name("J1") && !metadata_name("C0Z"), 313);
    const Char *index = "/" PROBE_DESTINATION "/" SPOOL;
    FileRef staged = storage_compact_begin(store);
    CHECK(staged && !write_new(volume, index, "original", 8) &&
          !write_exact(staged, "corrupt", 7) &&
          storage_compact_index(store, staged, false, id) == storageOk &&
          contents(volume, index, "original") && !VFSFileDelete(volume, index) &&
          !ensure_absent(volume, "/" PROBE_DESTINATION "/" META_NEW), 316);
    const Char *orphan = "/" PROBE_DESTINATION "/" META_OLD;
    CHECK(!write_new(volume, orphan, "unknown", 7) &&
          storage_open(store, PROBE_DESTINATION, binding) == storageRecoveryNeeded &&
          contents(volume, orphan, "unknown") && !VFSFileDelete(volume, orphan) &&
          storage_open(store, PROBE_DESTINATION, binding) == storageOk, 314);
    error = check_root_backup(store, binding);
done:
    FtrUnregister(PROBE_CREATOR, PROBE_FAIL);
    return error;
}
