/* Small, non-aligned slices exercise exactly the deployed VFS state
 * machine, including the short final block. Each trial discards the whole
 * in-memory transfer and opens the card again with just its binding. */
#define PATCH_FILE "patch.bin"
#define PATCH_PATH "/" PROBE_DESTINATION "/" PATCH_FILE
#define PACK_PATH "/" PROBE_DESTINATION "/" TEMP_NAME

static void patch_version(PalmStorage *store, const Char *text, UInt8 version[32])
{
    Sha256 list;
    sha256_init(&list);
    for (UInt16 at = 0; text[at];) {
        UInt8 hash[32];
        UInt16 size = StrLen(text + at);
        if (size > 4) size = 4;
        palm_sha256_digest(&store->nativeHash, text + at, size, hash);
        sha256_update(&list, hash, 32);
        at += size;
    }
    sha256_final(&list, version);
}

static Boolean simulate_reset(PalmStorage *store)
{
    /* Release the emulator's handles, bypassing normal close/abort. */
    if (store->file && VFSFileClose(store->file)) return false;
    if (store->previous && VFSFileClose(store->previous)) return false;
    storage_on_unmount(store, store->volume);
    return true;
}

static Boolean change_byte(UInt16 volume, const Char *path, UInt32 offset, Char value)
{
    FileRef file;
    if (VFSFileOpen(volume, path, vfsModeReadWrite, &file)) return false;
    Err error = VFSFileSeek(file, vfsOriginBeginning, (Int32)offset);
    if (!error) error = write_exact(file, &value, 1);
    return finish_handle(file, error) == errNone;
}

/* Each trial changes the selected block and the short final block. */
static Boolean stage_patch(PalmStorage *store, const Char *next, const UInt8 version[32],
                           UInt16 first)
{
    UInt16 size = StrLen(next), last = (size - 1) & ~3U;
    StoragePatchPlan plan = {.size = size, .blockSize = 4, .bytes = size - last,
                             .count = 1, .offsets = {first}};
    if (first != last) {
        plan.offsets[plan.count++] = last;
        plan.bytes += 4;
    }
    if (storage_file_begin(store, PATCH_FILE, size, version, false, 4) != storageOk ||
        storage_patch_begin(store, &plan) != storageChecking) return false;
    UInt8 scratch[3];
    StorageResult result;
    do {
        result = storage_file_prepare_step(store, scratch, sizeof(scratch));
    } while (result == storageChecking);
    if (result != storageOk || store->previousOffset != size ||
        store->patch->prefixBytes != (first > 4 ? first : 0)) return false;
    for (UInt16 offset = 0; offset < size; offset += 4) {
        StorageBlockCopy copy;
        UInt16 count = offset == last ? size - last : 4;
        UInt8 expected[32];
        palm_sha256_digest(&store->nativeHash, next + offset, count, expected);
        result = storage_file_reuse_step(store, &copy, offset, count, expected, scratch, sizeof(scratch));
        if (offset == first || offset == last) {
            if (result != storageMissing) return false;
            sha256_init(&copy.hash);
            if (storage_file_write(store, next + offset, count, &copy.hash) != storageOk) return false;
            UInt8 got[32];
            sha256_final(&copy.hash, got);
            if (!digest_equal(expected, got)) return false;
        } else if (result != storageOk) return false;
    }
    return true;
}

static UInt16 __attribute__((noinline)) check_patch_prefix(PalmStorage *store,
                                                          const StorageBinding *binding)
{
    /* Cross a SHA compression boundary both exactly and with a buffered
     * tail. The first block alone already shares the whole-file digest. */
    enum { secondBlock, lateBlock, shortTail, resetLate, corruptPrefix };
    static const UInt16 offsets[] = {4, 68, 96, 64, 68};
    UInt16 error = 0, volume = store->volume;
    Char text[99], actual[98];
    UInt8 version[32], digest[32], scratch[16];
    CatalogBaseline baseline;
    Boolean found;
    MemSet(text, sizeof(actual), 'a');
    text[sizeof(actual)] = 0;
    CHECK(begin(store, PATCH_FILE, text, 3) == storageOk &&
          storage_file_finish(store) == storageOk, 360);
    for (UInt16 trial = secondBlock; trial <= corruptPrefix; ++trial) {
        text[offsets[trial]] ^= 32;
        text[97] ^= 32;
        patch_version(store, text, version);
        CHECK(stage_patch(store, text, version, offsets[trial]), 361 + trial);
        CHECK(storage_patch_finish_step(store, scratch, sizeof(scratch)) == storageChecking &&
              store->patch->phase == patchApplying, 366);
        if (trial == resetLate) {
            /* Recovery has no in-memory prefix, even on a late change. */
            CHECK(storage_patch_finish_step(store, scratch, 1) == storageChecking &&
                  simulate_reset(store), 367);
        } else {
            while (store->patch->phase == patchApplying)
                CHECK(storage_patch_finish_step(store, scratch, 2) == storageChecking, 368);
            if (trial == corruptPrefix) {
                /* Damage an unchanged block just before the first readback
                 * slice. A cached prefix must never authorize those bytes. */
                CHECK(!VFSFileClose(store->previous), 369);
                store->previous = vfsInvalidFileRef;
                CHECK(change_byte(volume, PATCH_PATH, 65, '!') &&
                      storage_open_local(store, PATCH_FILE, &store->previous) == storageOk, 370);
            }
            StorageResult result;
            do {
                result = storage_patch_finish_step(store, scratch, 3);
            } while (result == storageChecking);
            if (trial == corruptPrefix) {
                CHECK(result == storageRecoveryNeeded &&
                      !catalog_read(store, PATCH_FILE, &baseline, &found) && found &&
                      !digest_equal(version, baseline.version) && simulate_reset(store) &&
                      storage_open(store, PROBE_DESTINATION, binding) == storageRecoveryNeeded &&
                      change_byte(volume, PATCH_PATH, 65, text[65]), 371);
            } else CHECK(result == storageOk, 372);
        }
        CHECK(storage_open(store, PROBE_DESTINATION, binding) == storageOk &&
              !read_fixed(volume, PATCH_PATH, actual, sizeof(actual)) &&
              !MemCmp(actual, text, sizeof(actual)), 373);
        palm_sha256_digest(&store->nativeHash, actual, sizeof(actual), digest);
        CHECK(!catalog_read(store, PATCH_FILE, &baseline, &found) && found &&
              digest_equal(version, baseline.version) && digest_equal(digest, baseline.digest), 374);
    }
done:
    return error;
}

static UInt16 __attribute__((noinline)) check_patch_recovery(PalmStorage *store,
                                                            const StorageBinding *binding)
{
    const Char *old = "aaaabbbbccccddddeeeeffffgg", *next = "AAAAbbbbccccddddeeeeffffGG";
    UInt16 volume = store->volume, error = 0;
    UInt8 version[32], digest[32], scratch[16];
    Boolean found;
    CatalogBaseline baseline;
    enum { beforeCommit, shortMarker, lostMarkerAck, afterMarker, tornWrite, betweenWrites,
           secondReset, afterWrites, shortCatalog, tornCatalog, afterCatalog, afterUnlink,
           badPayload, missingPayload, editOutside, editInside, orderlyClose, normalFinish };
    CHECK(begin(store, PATCH_FILE, old, 1) == storageOk && storage_file_finish(store) == storageOk, 223);
    CHECK(!write_new(volume, PROBE_JOURNAL(JOURNAL_TEMP), "torn", 4) &&
          storage_open(store, PROBE_DESTINATION, binding) == storageOk, 224);
    for (UInt16 test = beforeCommit; test <= normalFinish; ++test) {
        patch_version(store, next, version);
        CHECK(stage_patch(store, next, version, 0), 225);
        StorageResult result = storageChecking;
        if (test == beforeCommit) {
            CHECK(!write_new(volume, PROBE_JOURNAL(JOURNAL_TEMP), "torn", 4), 226);
        } else {
            if (test == shortMarker || test == lostMarkerAck)
                CHECK(!FtrSet(PROBE_CREATOR, PROBE_FAIL,
                      test == shortMarker ? FAIL_REUSE_WRITE : FAIL_PATCH_MARKER), 227);
            result = storage_patch_finish_step(store, scratch, sizeof(scratch));
            if (test == shortMarker || test == lostMarkerAck) {
                CHECK(result == storageRecoveryNeeded, 228);
            } else {
                CHECK(result == storageChecking && store->patch->phase == patchApplying &&
                      !store->stageStarted, 229);
            }
        }
        if (test == tornWrite) {
            CHECK(!FtrSet(PROBE_CREATOR, PROBE_FAIL, FAIL_REUSE_WRITE) &&
                  storage_patch_finish_step(store, scratch, 4) == storageRecoveryNeeded, 230);
        } else if (test == betweenWrites || test == secondReset || test >= badPayload) {
            CHECK(storage_patch_finish_step(store, scratch, test == betweenWrites ? 4 : 1) ==
                  storageChecking, 231);
        }
        if ((test >= afterWrites && test <= afterUnlink) || test == normalFinish) {
            while (store->patch->phase == patchApplying)
                CHECK(storage_patch_finish_step(store, scratch, 2) == storageChecking, 232);
            if (test != afterWrites) {
                if (test != normalFinish) {
                    UInt32 failure = test == shortCatalog ? FAIL_PATCH_CATALOG :
                        test == tornCatalog ? FAIL_PATCH_TORN_ROW :
                        test == afterCatalog ? FAIL_PATCH_DELETE : FAIL_PATCH_CLEANUP;
                    CHECK(!FtrSet(PROBE_CREATOR, PROBE_FAIL, failure), 233);
                }
                do {
                    result = storage_patch_finish_step(store, scratch, 3);
                } while (result == storageChecking);
                CHECK(result == (test == normalFinish ? storageOk : storageRecoveryNeeded), 234);
            }
        }
        if (test == orderlyClose) {
            storage_close(store);
            CHECK(contents(volume, PATCH_PATH, next), 235);
        } else {
            CHECK(simulate_reset(store), 236);
        }
        if (test == secondReset) {
            CHECK(!FtrSet(PROBE_CREATOR, PROBE_FAIL, FAIL_REUSE_WRITE) &&
                  storage_open(store, PROBE_DESTINATION, binding) == storageRecoveryNeeded, 237);
        }
        if (test == missingPayload) {
            CHECK(!VFSFileRename(volume, PACK_PATH, "PSYNC.SAV") &&
                  storage_open(store, PROBE_DESTINATION, binding) == storageRecoveryNeeded &&
                  !VFSFileRename(volume, "/" PROBE_DESTINATION "/PSYNC.SAV", TEMP_NAME), 243);
        }
        if (test == badPayload || test == editInside || test == editOutside) {
            const Char *path = test == badPayload ? PACK_PATH : PATCH_PATH;
            UInt32 offset = test == badPayload ? sizeof(StoragePatchPlan) : test == editInside ? 0 : 12;
            Char saved = test == badPayload ? old[0] : test == editInside ? next[0] : old[12];
            Char mixed[27];
            StrCopy(mixed, old);
            mixed[0] = next[0];
            if (test != badPayload) mixed[offset] = '!';
            CHECK(change_byte(volume, path, offset, '!') &&
                  storage_open(store, PROBE_DESTINATION, binding) == storageRecoveryNeeded &&
                  contents(volume, PATCH_PATH, mixed) &&
                  change_byte(volume, path, offset, saved), 238);
        }
        CHECK(storage_open(store, PROBE_DESTINATION, binding) == storageOk, 239);
        CHECK(!ensure_absent(volume, PACK_PATH) &&
              !ensure_absent(volume, PROBE_JOURNAL(JOURNAL_A)) &&
              !ensure_absent(volume, PROBE_JOURNAL(JOURNAL_B)) &&
              !ensure_absent(volume, PROBE_JOURNAL(JOURNAL_TEMP)), 240);
        if (test <= shortMarker) {
            CHECK(contents(volume, PATCH_PATH, old), 241);
            continue;
        }
        palm_sha256_digest(&store->nativeHash, next, 26, digest);
        CHECK(contents(volume, PATCH_PATH, next) &&
              !catalog_read(store, PATCH_FILE, &baseline, &found) && found &&
              digest_equal(baseline.version, version) && digest_equal(baseline.digest, digest), 242);
        const Char *swap = old;
        old = next;
        next = swap;
    }
    error = check_patch_prefix(store, binding);
done:
    return error;
}
