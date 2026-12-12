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
            CHECK(VFSFileDelete(volume, "/" PROBE_DESTINATION "/" JOURNAL_B) == errNone, 305);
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
        CHECK(store->scanCache && !catalog_read(store, history, &latest, &found) && found &&
              digest_equal(latest.version, id), 308);
        CHECK(FtrSet(PROBE_CREATOR, PROBE_FAIL, fault) == errNone &&
              storage_compact_catalog(store) == storageRecoveryNeeded, 309);
        storage_close(store);
        /* A second interruption must leave the original and marker intact. */
        CHECK(!FtrSet(PROBE_CREATOR, PROBE_FAIL,
                      fault == FAIL_META_INSTALL ? FAIL_META_RECOVER : FAIL_META_CLEAN) &&
              storage_open(store, PROBE_DESTINATION, binding) == storageRecoveryNeeded &&
              ensure_absent(volume, "/" PROBE_DESTINATION "/" META_OLD) == vfsErrFileAlreadyExists &&
              ensure_absent(volume, "/" PROBE_DESTINATION "/" JOURNAL_B) == vfsErrFileAlreadyExists, 315);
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
              !ensure_absent(volume, "/" PROBE_DESTINATION "/" JOURNAL_B), 312);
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
done:
    FtrUnregister(PROBE_CREATOR, PROBE_FAIL);
    return error;
}
