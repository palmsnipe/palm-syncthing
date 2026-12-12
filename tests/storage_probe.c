/* Palm OS integration probe. Run only with a disposable SD image. */
#include <PalmOS.h>
#include <VFSMgr.h>
#include "../src/manifest.h"

/* Inject failures at the VFS boundary without interrupting the device. */
static Err probe_rename(UInt16 volume, const Char *path, const Char *name);
static Err probe_delete(UInt16 volume, const Char *path);
static Err probe_read(FileRef file, UInt32 size, void *data, UInt32 *count);
static Err probe_write(FileRef file, UInt32 size, const void *data, UInt32 *count);
static Err probe_seek(FileRef file, FileOrigin origin, Int32 offset);
static Err probe_close(FileRef file);
static Err probe_open(UInt16 volume, const Char *path, UInt16 mode, FileRef *file);
static Err probe_enumerate(FileRef directory, UInt32 *iterator, FileInfoType *info);
#define PROBE_DESTINATION "PalmSyncthing"
#define PROBE_ROOT(name) "/" PROBE_DESTINATION "/" name
#define PROBE_JOURNAL(name) PROBE_ROOT(JOURNAL_DIR "/" name)
#define PROBE_CREATOR 'PsPb'
#define PROBE_FAIL 1
#define PROBE_CLOSE_FILE 2
#define FAIL_PAYLOAD_INSTALL 1
#define FAIL_CHECKPOINT_READ 4
#define FAIL_ENTRY_READ 5
#define FAIL_ARCHIVE_CLOSE 6
#define FAIL_REUSE_READ 7
#define FAIL_REUSE_REWIND 8
#define FAIL_REUSE_WRITE 9
#define FAIL_PATCH_MARKER 10
#define FAIL_PATCH_CATALOG 11
#define FAIL_PATCH_DELETE 12
#define FAIL_PATCH_CLEANUP 13
#define FAIL_PATCH_TORN_ROW 14
#define FAIL_JOURNAL_ACK 15
#define FAIL_JOURNAL_BEFORE 16
#define FAIL_JOURNAL_READ 17
#define FAIL_JOURNAL_BOTH 18
#define FAIL_JOURNAL_WRONG 19
#define FAIL_META_INSTALL 20
#define FAIL_META_CLEAN 21
#define FAIL_META_RECOVER 22
#define SHORT_CATALOG_BATCH 23
#define FAIL_DIRECTORY 24
#define PROBE_OPENS 3
#define PROBE_ORIGINAL PROBE_ROOT("Original file.txt")
#define VFSFileOpen probe_open
#define VFSDirEntryEnumerate probe_enumerate
#define VFSFileRename probe_rename
#define VFSFileDelete probe_delete
#define VFSFileRead probe_read
#define VFSFileWrite probe_write
#define VFSFileSeek probe_seek
#define VFSFileClose probe_close
#include "../src/storage.c"
#include "../src/manifest.c"
#undef VFSFileRename
#undef VFSFileDelete
#undef VFSFileRead
#undef VFSFileWrite
#undef VFSFileSeek
#undef VFSFileClose
#undef VFSDirEntryEnumerate
#undef VFSFileOpen

static Err probe_open(UInt16 volume, const Char *path, UInt16 mode, FileRef *file)
{
    UInt32 count;
    if (!StrCompare(path, PROBE_ORIGINAL) && !FtrGet(PROBE_CREATOR, PROBE_OPENS, &count)) {
        if (!(mode & vfsModeExclusive) || FtrSet(PROBE_CREATOR, PROBE_OPENS, count + 1))
            return vfsErrFileGeneric;
    }
    return VFSFileOpen(volume, path, mode, file);
}

static Err probe_enumerate(FileRef directory, UInt32 *iterator, FileInfoType *info)
{
    UInt32 failure;
    if (!FtrGet(PROBE_CREATOR, PROBE_FAIL, &failure) && failure == FAIL_DIRECTORY) {
        FtrUnregister(PROBE_CREATOR, PROBE_FAIL);
        return vfsErrFileGeneric;
    }
    return VFSDirEntryEnumerate(directory, iterator, info);
}

static Err probe_read(FileRef file, UInt32 size, void *data, UInt32 *count)
{
    UInt32 failure = 0;
    (void)FtrGet(PROBE_CREATOR, PROBE_FAIL, &failure);
    if (failure == FAIL_REUSE_READ) {
        FtrUnregister(PROBE_CREATOR, PROBE_FAIL);
        *count = 0;
        return vfsErrFileEOF;
    }
    if (failure == SHORT_CATALOG_BATCH && size > sizeof(CatalogRow)) {
        FtrUnregister(PROBE_CREATOR, PROBE_FAIL);
        size = sizeof(CatalogRow) + 1; /* Split a row inside a batch. */
    }
    if (failure == FAIL_CHECKPOINT_READ || (failure == FAIL_ENTRY_READ && size >= sizeof(ManifestEntry))) {
        FtrUnregister(PROBE_CREATOR, PROBE_FAIL);
        return vfsErrFileGeneric;
    }
    if (failure == FAIL_ARCHIVE_CLOSE) {
        /* Restore reads only from the archive. Target that exact handle. */
        FtrSet(PROBE_CREATOR, PROBE_CLOSE_FILE, file);
        FtrUnregister(PROBE_CREATOR, PROBE_FAIL);
    }
    return VFSFileRead(file, size, data, count);
}

static Err probe_write(FileRef file, UInt32 size, const void *data, UInt32 *count)
{
    UInt32 failure = 0;
    (void)FtrGet(PROBE_CREATOR, PROBE_FAIL, &failure);
    if (size == sizeof(CatalogRow) && failure == FAIL_PATCH_TORN_ROW) {
        CatalogRow torn = *(const CatalogRow *)data;
        torn.hash[0] ^= 1;
        FtrUnregister(PROBE_CREATOR, PROBE_FAIL);
        (void)VFSFileWrite(file, size, &torn, count);
        return vfsErrFileGeneric;
    }
    if (size && (failure == FAIL_REUSE_WRITE ||
                 (failure == FAIL_PATCH_CATALOG && size == sizeof(CatalogRow)))) {
        FtrUnregister(PROBE_CREATOR, PROBE_FAIL);
        --size;  /* A successful VFS call can still leave a short write. */
    }
    return VFSFileWrite(file, size, data, count);
}

static Err probe_seek(FileRef file, FileOrigin origin, Int32 offset)
{
    UInt32 failure;
    if (FtrGet(PROBE_CREATOR, PROBE_FAIL, &failure) == errNone && failure == FAIL_REUSE_REWIND) {
        FtrUnregister(PROBE_CREATOR, PROBE_FAIL);
        return vfsErrFileGeneric;
    }
    return VFSFileSeek(file, origin, offset);
}

static Err probe_close(FileRef file)
{
    Err error = VFSFileClose(file);
    UInt32 target;
    if (FtrGet(PROBE_CREATOR, PROBE_CLOSE_FILE, &target) == errNone && file == target) {
        FtrUnregister(PROBE_CREATOR, PROBE_CLOSE_FILE);
        return vfsErrFileGeneric;
    }
    return error;
}

static Err probe_rename(UInt16 volume, const Char *path, const Char *name)
{
    UInt32 failPublish = 0;
    (void)FtrGet(PROBE_CREATOR, PROBE_FAIL, &failPublish);
    /* The root downgrade guard has its own JT -> J1 rename. Inject
     * transaction failures only after that guard has been installed. */
    Boolean marker = !StrCompare(path, PROBE_JOURNAL(JOURNAL_TEMP));
    if (marker && failPublish >= FAIL_JOURNAL_ACK && failPublish <= FAIL_JOURNAL_WRONG) {
        FtrUnregister(PROBE_CREATOR, PROBE_FAIL);
        if (failPublish == FAIL_JOURNAL_BEFORE) return vfsErrFileGeneric;
        Err error = VFSFileRename(volume, path, name);
        if (error && error != vfsErrFileGeneric) return error;
        if (failPublish == FAIL_JOURNAL_BOTH)
            (void)write_new(volume, path, "torn", 4);
        if (failPublish == FAIL_JOURNAL_READ)
            FtrSet(PROBE_CREATOR, PROBE_FAIL, FAIL_CHECKPOINT_READ);
        if (failPublish == FAIL_JOURNAL_WRONG) {
            const Char *dest = PROBE_JOURNAL(JOURNAL_B);
            FileRef file;
            if (!VFSFileOpen(volume, dest, vfsModeWrite, &file))
                (void)finish_handle(file, write_exact(file, "X", 1));
        }
        return vfsErrFileGeneric;
    }
    if ((failPublish == FAIL_META_INSTALL && !StrCompare(base_name(path), META_NEW)) ||
        (failPublish == FAIL_META_RECOVER && !StrCompare(base_name(path), META_OLD))) {
        FtrUnregister(PROBE_CREATOR, PROBE_FAIL);
        return vfsErrFileGeneric;
    }
    if (failPublish == FAIL_PATCH_MARKER && marker && !StrCompare(name, JOURNAL_B)) {
        FtrUnregister(PROBE_CREATOR, PROBE_FAIL);
        /* The rename made it to the card but its acknowledgement did not. */
        (void)VFSFileRename(volume, path, name);
        return vfsErrVolumeBadRef;
    }
    if (failPublish == FAIL_PAYLOAD_INSTALL && StrCompare(base_name(path), TEMP_NAME) == 0) {
        FtrUnregister(PROBE_CREATOR, PROBE_FAIL);
        return vfsErrVolumeBadRef;
    }
    return VFSFileRename(volume, path, name);
}

static Err probe_delete(UInt16 volume, const Char *path)
{
    UInt32 failPublish = 0;
    (void)FtrGet(PROBE_CREATOR, PROBE_FAIL, &failPublish);
    if ((failPublish == 2 && StrCompare(base_name(path), BACKUP_NAME) == 0) ||
        (failPublish == FAIL_META_CLEAN && !StrCompare(base_name(path), META_OLD)) ||
        (failPublish == FAIL_PATCH_DELETE && !StrCompare(path, PROBE_JOURNAL(JOURNAL_B))) ||
        (failPublish == FAIL_PATCH_CLEANUP && !StrCompare(base_name(path), TEMP_NAME)) ||
        (failPublish == 3 && StrCompare(base_name(path), "delete.txt") == 0)) {
        FtrUnregister(PROBE_CREATOR, PROBE_FAIL);
        return vfsErrVolumeBadRef;
    }
    return VFSFileDelete(volume, path);
}

static StorageResult begin(PalmStorage *store, const Char *path, const Char *data, UInt8 version)
{
    UInt8 id[32], buffer[1024];
    StorageResult result;
    MemSet(id, sizeof(id), version);
    result = storage_file_begin(store, path, StrLen(data), id, false, 0);
    while (result == storageChecking)
        result = storage_file_prepare_step(store, buffer, sizeof(buffer));
    if (result == storageOk) result = storage_file_write(store, data, StrLen(data), NULL);
    return result;
}

static Boolean contents(UInt16 volume, const Char *path, const Char *expected)
{
    UInt8 data[32];
    UInt16 length = StrLen(expected);
    return read_fixed(volume, path, data, length) == errNone &&
           MemCmp(data, expected, length) == 0;
}

#define CHECK(condition, code) do { if (!(condition)) { error = (code); goto done; } } while (0)

#include "patch_probe.inc"
#include "sha256_probe.inc"
#include "manifest_probe.inc"
#include "metadata_probe.inc"

static UInt16 __attribute__((noinline)) check_original_open(PalmStorage *store)
{
    UInt16 error = 0, volume = store->volume;
    UInt32 opens;
    UInt8 hash[32];
    const Char *path = "Original file.txt";
    CHECK(begin(store, path, "same", 17) == storageOk && storage_file_finish(store) == storageOk, 430);
    storage_cache_catalog(store, true);
    CHECK(store->scanCache && !FtrSet(PROBE_CREATOR, PROBE_FAIL, FAIL_DIRECTORY) &&
          begin(store, path, "new", 18) == storageIo && !store->previous && !store->stageStarted &&
          contents(volume, PROBE_ORIGINAL, "same"), 431);
    /* The tracked spelling can still open and hash correctly after a
     * case-only rename. A current directory check must reject that alias. */
    CHECK(!VFSFileRename(volume, PROBE_ORIGINAL, "moved.tmp") &&
          !VFSFileRename(volume, PROBE_ROOT("moved.tmp"), "ORIGINAL file.txt") &&
          contents(volume, PROBE_ORIGINAL, "same"), 432);
    palm_sha256_digest(&store->nativeHash, "same", 4, hash);
    CHECK(storage_delete_received(store, path) == storageConflict &&
          !storage_open_verified_block(store, path, 0, 4, hash) &&
          begin(store, path, "new", 18) == storageConflict &&
          !store->previous && !store->stageStarted && contents(volume, PROBE_ORIGINAL, "same"), 433);
    /* A second reader prevents an exclusive open. A spelling conflict
     * must still be reported, and a shared handle must never be served. */
    FileRef reader;
    CHECK(!VFSFileOpen(volume, PROBE_ORIGINAL, vfsModeRead, &reader) &&
          begin(store, path, "new", 18) == storageConflict && !VFSFileClose(reader), 440);
    CHECK(!VFSFileRename(volume, PROBE_ROOT("ORIGINAL file.txt"), "moved.tmp") &&
          !VFSFileRename(volume, PROBE_ROOT("moved.tmp"), path), 434);
    CHECK(!VFSFileOpen(volume, PROBE_ORIGINAL, vfsModeRead, &reader) &&
          !storage_open_verified_block(store, path, 0, 4, hash) &&
          storage_delete_received(store, path) == storageIo &&
          begin(store, path, "new", 18) == storageIo && !store->previous && !store->stageStarted &&
          !VFSFileClose(reader), 441);
    /* Count only opens of the payload. Each operation should issue
     * one exclusive open and release it before the next operation. */
    CHECK(!FtrSet(PROBE_CREATOR, PROBE_OPENS, 0), 435);
    FileRef block = storage_open_verified_block(store, path, 0, 4, hash);
    CHECK(block && !VFSFileClose(block) && !FtrGet(PROBE_CREATOR, PROBE_OPENS, &opens) && opens == 1, 436);
    CHECK(begin(store, path, "same", 17) == storageUnchanged &&
          !FtrGet(PROBE_CREATOR, PROBE_OPENS, &opens) && opens == 2, 437);
    CHECK(begin(store, path, "new", 18) == storageOk && storage_file_finish(store) == storageOk &&
          !FtrGet(PROBE_CREATOR, PROBE_OPENS, &opens) && opens == 3 &&
          !FtrUnregister(PROBE_CREATOR, PROBE_OPENS) && contents(volume, PROBE_ORIGINAL, "new"), 438);
    CHECK(!FtrSet(PROBE_CREATOR, PROBE_OPENS, 0) && storage_delete_received(store, path) == storageOk &&
          !FtrGet(PROBE_CREATOR, PROBE_OPENS, &opens) && opens == 1 &&
          !FtrUnregister(PROBE_CREATOR, PROBE_OPENS) && !ensure_absent(volume, PROBE_ORIGINAL), 439);
done:
    FtrUnregister(PROBE_CREATOR, PROBE_FAIL);
    FtrUnregister(PROBE_CREATOR, PROBE_OPENS);
    storage_cache_catalog(store, false);
    return error;
}

static UInt16 check_block_reuse(PalmStorage *store, const StorageBinding *binding)
{
    const Char *path = "delta.bin", *full = "/" PROBE_DESTINATION "/delta.bin";
    const Char *old = "abcdefghijklmno", *next = "abcde12345klmno!";
    UInt8 version[32], hash[32], buffer[3];
    StorageBlockCopy copy;
    UInt16 error = 0;
    CHECK(begin(store, path, old, 1) == storageOk && storage_file_finish(store) == storageOk, 160);
    MemSet(version, sizeof(version), 2);
    /* Limit each call to three bytes, including a mismatch with an unaligned
     * prefix. Rewinding must restore the buffered bytes of the file digest. */
    enum { cancelCopy, shortRead, shortWrite, failedRewind, failedTail, failedPublish, completeCopy };
    for (UInt16 trial = cancelCopy; trial <= completeCopy; ++trial) {
        StorageResult result = storage_file_begin(store, path, StrLen(next), version, false, 5);
        CHECK(result == storageOk && store->originalCheck == checkPrefix, 161);
        CHECK(!store->written && !store->previousOffset, 162);
        palm_sha256_digest(&store->nativeHash, next, 5, hash);
        CHECK(storage_file_reuse_step(store, &copy, 0, 5, hash, buffer, 3) == storageChecking &&
              store->written == 3, 163);
        if (trial == cancelCopy || trial == shortRead || trial == shortWrite) {
            if (trial == shortRead) {
                CHECK(FtrSet(PROBE_CREATOR, PROBE_FAIL, FAIL_REUSE_READ) == errNone, 164);
                CHECK(storage_file_reuse_step(store, &copy, 0, 5, hash, buffer, 3) == storageIo, 165);
            } else if (trial == shortWrite) {
                CHECK(FtrSet(PROBE_CREATOR, PROBE_FAIL, FAIL_REUSE_WRITE) == errNone, 191);
                CHECK(storage_file_reuse_step(store, &copy, 0, 5, hash, buffer, 3) == storageFull &&
                      store->written == 3, 192);
            }
            storage_file_abort(store);
            CHECK(contents(store->volume, full, old) &&
                  ensure_absent(store->volume, "/" PROBE_DESTINATION "/" TEMP_NAME) == errNone &&
                  ensure_absent(store->volume, PROBE_JOURNAL(JOURNAL_A)) == errNone, 166);
            continue;
        }
        CHECK(storage_file_reuse_step(store, &copy, 0, 5, hash, buffer, 3) == storageOk, 167);
        palm_sha256_digest(&store->nativeHash, next + 5, 5, hash);
        CHECK(storage_file_reuse_step(store, &copy, 5, 5, hash, buffer, 3) == storageChecking, 168);
        if (trial == failedRewind) {
            CHECK(FtrSet(PROBE_CREATOR, PROBE_FAIL, FAIL_REUSE_REWIND) == errNone, 169);
            CHECK(storage_file_reuse_step(store, &copy, 5, 5, hash, buffer, 3) == storageIo, 170);
            storage_file_abort(store);
            CHECK(contents(store->volume, full, old), 171);
            continue;
        }
        CHECK(storage_file_reuse_step(store, &copy, 5, 5, hash, buffer, 3) == storageChecking &&
              store->written == 5 && store->previousOffset == 10, 172);
        CHECK(storage_file_write(store, next + 5, 5, NULL) == storageIo, 179);
        if (trial == failedTail) {
            CHECK(FtrSet(PROBE_CREATOR, PROBE_FAIL, FAIL_REUSE_READ) == errNone, 180);
            CHECK(storage_file_reuse_step(store, &copy, 5, 5, hash, buffer, 3) == storageIo &&
                  !store->stageStarted && contents(store->volume, full, old), 181);
            continue;
        }
        CHECK(storage_file_reuse_step(store, &copy, 5, 5, hash, buffer, 3) == storageChecking &&
              store->previousOffset == 13 && store->written == 5, 182);
        CHECK(storage_file_reuse_step(store, &copy, 5, 5, hash, buffer, 3) == storageMissing &&
              store->previousOffset == 15 && store->written == 5, 183);
        CHECK(storage_file_write(store, next + 5, 5, NULL) == storageOk, 173);
        palm_sha256_digest(&store->nativeHash, next + 10, 5, hash);
        CHECK(storage_file_reuse_step(store, &copy, 10, 5, hash, buffer, 3) == storageChecking &&
              storage_file_reuse_step(store, &copy, 10, 5, hash, buffer, 3) == storageOk, 174);
        CHECK(storage_file_reuse_step(store, &copy, 15, 1, hash, buffer, 3) == storageMissing &&
              storage_file_write(store, next + 15, 1, NULL) == storageOk, 175);
        if (trial == failedPublish) {
            CHECK(FtrSet(PROBE_CREATOR, PROBE_FAIL, FAIL_PAYLOAD_INSTALL) == errNone &&
                  storage_file_finish(store) == storageRecoveryNeeded, 176);
            storage_close(store);
            CHECK(storage_open(store, PROBE_DESTINATION, binding) == storageOk &&
                  contents(store->volume, full, old), 177);
        } else {
            CHECK(storage_file_finish(store) == storageOk && contents(store->volume, full, next) &&
                  begin(store, path, next, 2) == storageUnchanged, 178);
        }
    }
done:
    return error;
}

static UInt16 check_known_changes(PalmStorage *store)
{
    const Char *path = "known.bin", *full = "/" PROBE_DESTINATION "/known.bin";
    const Char *old = "aaabbbcccdd", *next = "aaa111222dd";
    UInt8 version[32], hash[32], buffer[3];
    StorageBlockCopy copy;
    UInt16 error = 0;
    CHECK(begin(store, path, old, 1) == storageOk && storage_file_finish(store) == storageOk, 193);
    MemSet(version, sizeof(version), 2);
    CHECK(storage_file_begin(store, path, 11, version, false, 3) == storageOk, 194);
    /* A known miss at offset zero cannot bypass a failed original read. */
    CHECK(storage_file_reuse_step(store, &copy, 0, 3, NULL, buffer, 3) == storageChecking &&
          !store->written && !store->previousOffset, 195);
    CHECK(FtrSet(PROBE_CREATOR, PROBE_FAIL, FAIL_REUSE_READ) == errNone &&
          storage_file_reuse_step(store, &copy, 0, 3, NULL, buffer, 3) == storageIo &&
          !store->stageStarted && contents(store->volume, full, old), 196);

    CHECK(storage_file_begin(store, path, 11, version, false, 3) == storageOk, 197);
    palm_sha256_digest(&store->nativeHash, next, 3, hash);
    CHECK(storage_file_reuse_step(store, &copy, 0, 3, hash, buffer, 3) == storageOk, 198);
    /* Fail any speculative VFS write, including one followed by a rewind. */
    CHECK(FtrSet(PROBE_CREATOR, PROBE_FAIL, FAIL_REUSE_WRITE) == errNone, 204);
    CHECK(storage_file_reuse_step(store, &copy, 3, 3, NULL, buffer, 3) == storageChecking &&
          store->previousOffset == 3 && storage_file_write(store, next + 3, 3, NULL) == storageIo, 199);
    StorageResult result;
    do {
        result = storage_file_reuse_step(store, &copy, 3, 3, hash, buffer, 3);
    } while (result == storageChecking);
    CHECK(result == storageMissing && store->previousOffset == 11 &&
          store->written == 3 && FtrUnregister(PROBE_CREATOR, PROBE_FAIL) == errNone, 200);
    CHECK(storage_file_write(store, next + 3, 3, NULL) == storageOk &&
          FtrSet(PROBE_CREATOR, PROBE_FAIL, FAIL_REUSE_WRITE) == errNone &&
          storage_file_reuse_step(store, &copy, 6, 3, NULL, buffer, 3) == storageMissing &&
          store->written == 6 && FtrUnregister(PROBE_CREATOR, PROBE_FAIL) == errNone, 201);
    CHECK(storage_file_write(store, next + 6, 3, NULL) == storageOk, 202);
    palm_sha256_digest(&store->nativeHash, next + 9, 2, hash);
    CHECK(storage_file_reuse_step(store, &copy, 9, 2, hash, buffer, 3) == storageOk &&
          storage_file_finish(store) == storageOk && contents(store->volume, full, next) &&
          begin(store, path, next, 2) == storageUnchanged, 203);
done:
    return error;
}

static UInt16 check_truncated_prefix(PalmStorage *store, const StorageBinding *binding)
{
    const Char *path = "prefix.bin", *full = "/" PROBE_DESTINATION "/prefix.bin";
    const Char *old = "keep me and check the tail";
    const Char *shorter = "keep me";
    UInt8 version[32], hash[32], buffer[7];
    StorageBlockCopy copy;
    UInt16 error = 0;
    CHECK(begin(store, path, old, 1) == storageOk && storage_file_finish(store) == storageOk, 184);
    MemSet(version, sizeof(version), 2);
    palm_sha256_digest(&store->nativeHash, shorter, 7, hash);
    for (UInt16 trial = 0; trial < 2; ++trial) {
        CHECK(storage_file_begin(store, path, 7, version, false, 7) == storageOk, 185);
        CHECK(storage_file_reuse_step(store, &copy, 0, 7, hash, buffer, 7) == storageChecking &&
              store->written == 7 && store->previousOffset == 7, 186);
        /* Even with every target byte staged we have no permission to
         * publish until the entire discarded suffix has been checked. */
        CHECK(storage_file_finish(store) == storageIo, 187);
        if (!trial) {
            /* Simulate losing the open handles before normal abort cleanup. */
            CHECK(VFSFileClose(store->file) == errNone &&
                  VFSFileClose(store->previous) == errNone, 188);
            storage_on_unmount(store, store->volume);
            CHECK(storage_open(store, PROBE_DESTINATION, binding) == storageOk &&
                  contents(store->volume, full, old) &&
                  ensure_absent(store->volume, "/" PROBE_DESTINATION "/" TEMP_NAME) == errNone, 189);
            continue;
        }
        StorageResult result;
        do {
            result = storage_file_reuse_step(store, &copy, 0, 7, hash, buffer, 7);
        } while (result == storageChecking);
        CHECK(result == storageOk && storage_file_finish(store) == storageOk &&
              begin(store, path, shorter, 2) == storageUnchanged, 190);
    }
done:
    return error;
}

static UInt16 check_index_cache(PalmStorage *store)
{
    UInt16 error = 0;
    FileRef file = vfsInvalidFileRef;
    ManifestLinks *links = MemPtrNew(MANIFEST_LINK_BYTES(MANIFEST_MAX_BITS));
    Manifest index;
    ManifestEntry entry;
    BepFile item = {.name_valid = 1, .invalid = 1, .type = BEP_DIRECTORY, .sequence = 1};
    uint64_t sequence;
    UInt32 entries;
    Boolean found;

    CHECK(links, 87);
    /* Exercise both capacities without thousands of VFS writes. Count
     * distinct slots rather than successful probes, including wraparound. */
    index.links = links;
    for (UInt16 bits = MANIFEST_CACHE_BITS; bits <= MANIFEST_MAX_BITS; ++bits) {
        UInt16 count = 1U << bits;
        for (UInt16 blocks = 0; blocks <= 1; ++blocks) {
            MemSet(links, MANIFEST_LINK_BYTES(bits), 0);
            links->bits = bits;
            UInt32 at = START_OFFSET;
            UInt16 retained = 0;
            for (UInt16 i = 0; i < count; ++i) {
                ManifestLink *slot = LinkSlot(&index, at);
                if (!slot->offset) ++retained;
                slot->offset = at;
                at += sizeof(ManifestEntry) + blocks * sizeof(BepBlock);
            }
            CHECK(retained >= count - 4, 420);
        }
    }
    MemSet(links, MANIFEST_LINK_BYTES(MANIFEST_MAX_BITS), 0);
    links->bits = MANIFEST_MAX_BITS;
    CHECK(storage_local_index(store, &file) == storageOk &&
          manifest_open(&index, file, 1, INT64_MAX, &sequence, &entries, links), 88);
    StrCopy(item.name, "notes");
    manifest_begin_file(&index);
    CHECK(manifest_end_file(&index, &item) &&
          manifest_checkpoint(&index, 1, item.sequence), 89);
    MemSet(links->slots, (1UL << links->bits) * sizeof(ManifestLink), 0);
    CHECK(manifest_open(&index, file, 1, INT64_MAX, &sequence, &entries, links) &&
          entries == 1 && sequence == 1 && !index.replayable, 90);
    UInt16 warmed = 0;
    for (UInt16 i = 0; i < (1U << links->bits); ++i)
        warmed += links->slots[i].offset != 0;
    CHECK(warmed == 1 && manifest_find_checked(&index, "notes", &entry, &found) && found, 99);

    StrCopy(item.name, "NOTES");
    item.invalid = 0;
    ++item.sequence;
    manifest_begin_file(&index);
    CHECK(manifest_end_file(&index, &item) &&
          manifest_checkpoint(&index, 1, item.sequence), 91);
    CHECK(!manifest_find_checked(&index, "notes", &entry, &found), 92);
    for (UInt16 failure = FAIL_CHECKPOINT_READ; failure <= FAIL_ENTRY_READ; ++failure) {
        CHECK(FtrSet(PROBE_CREATOR, PROBE_FAIL, failure) == errNone, 140);
        CHECK(!manifest_open(&index, file, 1, INT64_MAX, &sequence, &entries, NULL), 141);
        CHECK(manifest_open(&index, file, 1, INT64_MAX, &sequence, &entries, NULL) &&
              entries == 2 && sequence == 2, 142);
    }
    MemSet(links->slots, (1UL << links->bits) * sizeof(ManifestLink), 0);
    CHECK(manifest_open(&index, file, 1, INT64_MAX, &sequence, &entries, links) &&
          entries == 2 && index.replayable && !manifest_find_checked(&index, "notes", &entry, &found), 93);

    CHECK(manifest_next(&index, &entry) == manifestCollision, 94);
    UInt32 offset = index.next + offsetof(ManifestEntry, checksum);
    /* A peer deletion can arrive before the peer asks to restore its copy.
     * The ordinary lookup sees the deletion, while block requests may use
     * only the entry we actually offered in the current session. */
    CHECK(manifest_find_checked(&index, "NOTES", &entry, &found) && found &&
          manifest_advertise(&index, 17), 151);
    item.deleted = 1;
    ++item.sequence;
    manifest_begin_file(&index);
    CHECK(manifest_end_file(&index, &item) &&
          manifest_checkpoint(&index, 1, item.sequence), 152);
    CHECK(manifest_find_checked(&index, "NOTES", &entry, &found) && found &&
          entry.file.deleted && entry.file.sequence == 3, 153);
    CHECK(!manifest_find_advertised(&index, "NOTES", &entry, 0) &&
          !manifest_find_advertised(&index, "NOTES", &entry, 18) &&
          manifest_find_advertised(&index, "NOTES", &entry, 17) &&
          !entry.file.deleted && entry.file.sequence == 2, 154);
    /* The superseded spelling must no longer block the other case. */
    CHECK(manifest_find_checked(&index, "notes", &entry, &found) && found &&
          entry.file.sequence == 1, 155);
    manifest_rewind(&index);
    CHECK(manifest_next(&index, &entry) == manifestFile && entry.file.sequence == 1, 156);
    UInt16 checksum;
    CHECK(VFSFileSeek(file, vfsOriginBeginning, offset) == errNone &&
          read_exact(file, &checksum, sizeof(checksum)) == errNone, 96);
    checksum ^= 1;
    CHECK(VFSFileSeek(file, vfsOriginBeginning, offset) == errNone &&
          write_exact(file, &checksum, sizeof(checksum)) == errNone, 97);
    MemSet(links->slots, (1UL << links->bits) * sizeof(ManifestLink), 0);
    CHECK(manifest_open(&index, file, 1, INT64_MAX, &sequence, &entries, links) &&
          !entries && !sequence && !index.replayable && links->bits == MANIFEST_MAX_BITS, 98);
    for (UInt16 i = 0; i < (1U << links->bits); ++i)
        CHECK(!links->slots[i].offset, 95);

done:
    if (file) VFSFileClose(file);
    if (links) MemPtrFree(links);
    return error;
}

static UInt16 check_previous_blocks(PalmStorage *store)
{
    UInt16 error = 0;
    FileRef file;
    Manifest index;
    ManifestEntry entry = {.file = {.name_valid = 1, .size = 7, .block_size = 4}};
    ManifestBlocks previous = {.count = 1};
    BepBlock block = {.hash_valid = 1};
    uint64_t sequence;
    UInt32 entries;

    CHECK(storage_spool_open(store, &file) == storageOk &&
          manifest_open(&index, file, 0, 0, &sequence, &entries, NULL), 210);
    StrCopy(entry.file.name, "blocks.bin");
    store->originalCheck = checkPrefix;
    store->previousSize = 7;
    /* Only revision one was installed. Revision two differs in the first
     * block, while revision three differs from one only in the short tail. */
    for (UInt16 revision = 1; revision <= 3; ++revision) {
        entry.file.sequence = revision;
        manifest_begin_file(&index);
        block.offset = 0;
        block.size = 4;
        block.hash[0] = revision == 2;
        CHECK(manifest_add_block(&index, &block), 211);
        block.offset = 4;
        block.size = 3;
        block.hash[0] = revision == 3;
        CHECK(manifest_add_block(&index, &block) && manifest_end_file(&index, &entry.file) &&
              manifest_next(&index, &entry) == manifestFile, 212);
        if (revision == 1) {
            MemMove(store->previousVersion, entry.version, sizeof(entry.version));
            manifest_previous_blocks(&index, &entry, store, &previous);
            CHECK(!previous.count, 213);
        }
    }
    UInt32 current = index.current, next = index.next;
    manifest_previous_blocks(&index, &entry, store, &previous);
    CHECK(previous.count == 2 && manifest_block(&index, 0, &block) &&
          !manifest_block_differs(&index, &previous, 0, &block), 214);
    CHECK(manifest_block(&index, 1, &block) &&
          manifest_block_differs(&index, &previous, 1, &block), 215);
    --block.size;
    CHECK(!manifest_block_differs(&index, &previous, 1, &block), 216);
    ++block.size;
    ++block.offset;
    CHECK(!manifest_block_differs(&index, &previous, 1, &block), 217);
    --block.offset;
    CHECK(FtrSet(PROBE_CREATOR, PROBE_FAIL, FAIL_REUSE_READ) == errNone &&
          !manifest_block_differs(&index, &previous, 1, &block) &&
          manifest_block_differs(&index, &previous, 1, &block), 218);
    CHECK(FtrSet(PROBE_CREATOR, PROBE_FAIL, FAIL_ENTRY_READ) == errNone, 219);
    manifest_previous_blocks(&index, &entry, store, &previous);
    CHECK(!previous.count && !manifest_block_differs(&index, &previous, 1, &block), 220);
    manifest_previous_blocks(&index, &entry, store, &previous);
    CHECK(previous.count == 2 && index.current == current && index.next == next &&
          manifest_block_differs(&index, &previous, 1, &block), 221);
    store->previousVersion[0] ^= 1;
    manifest_previous_blocks(&index, &entry, store, &previous);
    CHECK(!previous.count, 222);
done:
    store->originalCheck = checkDone;
    store->previousSize = 0;
    MemSet(store->previousVersion, sizeof(store->previousVersion), 0);
    storage_spool_close(store);
    (void)VFSFileDelete(store->volume, "/" PROBE_DESTINATION "/" SPOOL);
    return error;
}

static UInt16 check_archive_pruning(PalmStorage *store)
{
    Char directory[ARCHIVE_DIR_SIZE], path[ARCHIVE_FILE_SIZE];
    const UInt32 first = 4000000000UL;
    archive_directory(store, "prune.txt", directory);
    if (check_directories(store, directory, true, true) != storageOk) return 113;
    /* Create 21 versions out of order so pruning must select a second batch. */
    for (UInt16 i = 0; i < 21; ++i) {
        StrPrintF(path, "%s/%010lu", directory, first + (i * 8) % 21);
        if (write_new(store->volume, path, "v", 1) != errNone) return 114;
    }
    store->versioning = VERSIONING_SIMPLE;
    prune_archive(store, directory);
    store->versioning = VERSIONING_OFF;
    UInt32 stamp;
    UInt16 count;
    if (archive_find(store->volume, directory, 0, 0, &stamp, &count) != errNone ||
        count != 3 || stamp != first + 20) return 115;
    for (UInt16 i = 0; i < 3; ++i) {
        StrPrintF(path, "%s/%010lu", directory, first + 18 + i);
        if (!contents(store->volume, path, "v")) return 116;
    }
    return 0;
}

static UInt16 check_nested_destinations(UInt16 volume, PalmStorage *store)
{
    static const Char path[] = "Picker Parent/Programs/Screenshots";
    static const Char local[] = "/Picker Parent/Programs/Screenshots/local.txt";
    UInt8 scope[STORAGE_BINDING_SIZE] = {0};
    StorageBinding binding, again;
    UInt16 error = 0;

    CHECK(storage_create_destination(volume, path) == storageParentMissing, 117);
    CHECK(storage_create_destination(volume, "Picker Parent") == storageOk, 118);
    CHECK(storage_create_destination(volume, "Picker Parent/Programs") == storageOk, 119);
    CHECK(storage_create_destination(volume, path) == storageOk, 120);
    CHECK(write_new(volume, local, "original", 8) == errNone, 121);
    CHECK(storage_bind(volume, path, scope, false, &binding) == storageAdoptionRequired, 122);
    CHECK(marker_absent(volume, "/Picker Parent/Programs/Screenshots") == storageOk, 123);
    CHECK(storage_bind(volume, path, scope, true, &binding) == storageOk, 124);
    CHECK(storage_bind(volume, path, scope, false, &again) == storageOk &&
          !MemCmp(&binding, &again, sizeof(binding)), 125);
    CHECK(storage_open(store, path, &binding) == storageOk, 126);
    CHECK(begin(store, "local.txt", "incoming", 1) == storageConflict &&
          contents(volume, local, "original"), 127);
    CHECK(begin(store, "new.txt", "download", 1) == storageOk && storage_file_finish(store) == storageOk &&
          contents(volume, "/Picker Parent/Programs/Screenshots/new.txt", "download"), 128);
    CHECK(storage_bind(volume, "Picker Parent", scope, true, &again) == storageOverlap, 129);
    CHECK(storage_bind(volume, "Picker Parent/Programs/Screenshots/Child", scope, true, &again) == storageOverlap, 130);
    CHECK(storage_create_destination(volume, "Picker Parent/Programs/Screenshots/Child") == storageOverlap, 131);
    CHECK(storage_bind(volume, "picker parent/Programs/Other", scope, true, &again) == storageConflict, 132);
    CHECK(storage_bind(volume, "Picker Parent/Programs/Screenshots 2", scope, false, &again) == storageOk, 133);
    CHECK(storage_bind(volume, PROBE_DESTINATION "/Child", scope, true, &again) == storageOverlap, 134);
    CHECK(storage_create_destination(volume, "Picker Parent/Programs/Empty") == storageOk &&
          storage_bind(volume, "Picker Parent/Programs/Empty", scope, false, &again) == storageOk, 135);

done:
    return error;
}

static UInt16 exercise(void)
{
    static const Char file[] = "Mixed Parent/Long File Name.txt";
    static const Char full[] = "/" PROBE_DESTINATION "/Mixed Parent/Long File Name.txt";
    UInt8 scope[16];
    UInt16 cards[2], count;
    StorageBinding binding, second;
    PalmStorage *store;
    FileRef fd;
    UInt16 error = 0;

    if (!storage_path_valid(file) || storage_path_valid("a/../b") ||
        storage_path_valid("/absolute") || storage_path_valid(JOURNAL_A) ||
        storage_path_valid(JOURNAL_DIR "/file") ||
        storage_path_valid("d/Foo~1.TXT") || storage_path_valid("d/CON.txt") ||
        storage_path_valid("trailing.")) return 1;

    store = MemPtrNew(sizeof(*store));
    if (!store) return 2;
    storage_init(store);
    MemSet(scope, sizeof(scope), 29);

    count = storage_list_cards(cards, 2);
    CHECK(count == 1, 3);
    CHECK(storage_bind(cards[0], PROBE_DESTINATION, scope, false, &binding) == storageOk, 4);
    CHECK(storage_open(store, PROBE_DESTINATION, &binding) == storageOk &&
          store->catalogMask == CATALOG_COMPACT_MASK, 5);
    /* Opening a folder should not allocate a directory. An unexpected
     * file with the reserved name must survive the failed open. */
    CHECK(!write_new(cards[0], PROBE_ROOT(JOURNAL_DIR), "reserved", 8) &&
          storage_open(store, PROBE_DESTINATION, &binding) == storageRecoveryNeeded &&
          contents(cards[0], PROBE_ROOT(JOURNAL_DIR), "reserved") &&
          !VFSFileDelete(cards[0], PROBE_ROOT(JOURNAL_DIR)) &&
          storage_open(store, PROBE_DESTINATION, &binding) == storageOk, 340);
    /* A short guard write cannot authorize staging or leave an active
     * marker in either layout. The next open can retry the transaction. */
    CHECK(!FtrSet(PROBE_CREATOR, PROBE_FAIL, FAIL_REUSE_WRITE) &&
          begin(store, "guard.txt", "unwritten", 1) == storageFull &&
          !ensure_absent(cards[0], PROBE_ROOT(JOURNAL_TEMP)) &&
          !ensure_absent(cards[0], PROBE_ROOT(JOURNAL_B)) &&
          !ensure_absent(cards[0], PROBE_JOURNAL(JOURNAL_A)) &&
          !ensure_absent(cards[0], PROBE_ROOT(TEMP_NAME)) &&
          storage_open(store, PROBE_DESTINATION, &binding) == storageOk, 341);
    error = check_sha256(&store->nativeHash);
    if (error) goto done;
    error = check_index_cache(store);
    if (error) goto done;
    error = check_previous_blocks(store);
    if (error) goto done;
    error = check_manifest_history(store);
    if (error) goto done;
    error = check_metadata(store, &binding);
    if (error) goto done;
    error = check_patch_recovery(store, &binding);
    if (error) goto done;
    error = check_archive_pruning(store);
    if (error) goto done;
    error = check_block_reuse(store, &binding);
    if (error) goto done;
    error = check_known_changes(store);
    if (error) goto done;
    error = check_truncated_prefix(store, &binding);
    if (error) goto done;
    UInt32 processor;
    if (FtrGet(sysFtrCreator, sysFtrNumProcessorID, &processor) == errNone &&
        (processor & sysFtrNumProcessorMask) == sysFtrNumProcessorXscale)
        CHECK(store->nativeHash.entry != NULL, 42);
    CHECK(storage_spool_open(store, &fd) == storageOk && fd != vfsInvalidFileRef, 6);
    CHECK(write_exact(fd, "index", 5) == errNone, 7);
    storage_spool_close(store);

    CHECK(begin(store, "delete.txt", "archive me", 1) == storageOk, 61);
    CHECK(storage_file_finish(store) == storageOk, 62);
    CHECK(FtrSet(PROBE_CREATOR, PROBE_FAIL, 3) == errNone, 63);
    CHECK(storage_delete_received(store, "delete.txt") == storageRecoveryNeeded, 64);
    CHECK(contents(cards[0], "/" PROBE_DESTINATION "/delete.txt", "archive me"), 65);
    storage_close(store);
    CHECK(storage_open(store, PROBE_DESTINATION, &binding) == storageOk, 66);
    CHECK(ensure_absent(cards[0], "/" PROBE_DESTINATION "/delete.txt") == errNone, 67);
    UInt32 stamp;
    CHECK(storage_version_find(store, "delete.txt", 0, &stamp) == storageOk && stamp, 68);
    CHECK(FtrSet(PROBE_CREATOR, PROBE_FAIL, FAIL_ARCHIVE_CLOSE) == errNone, 143);
    CHECK(storage_version_restore(store, "delete.txt", stamp, "restored.txt") == storageIo &&
          ensure_absent(cards[0], "/" PROBE_DESTINATION "/PSYNC.CPY") == errNone, 144);
    CHECK(storage_version_restore(store, "delete.txt", stamp, "restored.txt") == storageOk, 69);
    CHECK(contents(cards[0], "/" PROBE_DESTINATION "/restored.txt", "archive me"), 70);

    error = check_original_open(store);
    if (error) goto done;
    CHECK(storage_make_directory(store, "Empty Directory") == storageOk, 8);
    CHECK(begin(store, "empty.txt", "", 10) == storageOk, 30);
    CHECK(storage_file_finish(store) == storageOk, 31);
    CHECK(begin(store, "empty.txt", "", 10) == storageUnchanged, 32);
    CHECK(begin(store, "EMPTY.txt", "case", 10) == storageConflict, 33);
    CHECK(begin(store, file, "old", 11) == storageOk, 9);
    CHECK(storage_file_finish(store) == storageOk, 10);
    CHECK(begin(store, file, "old", 11) == storageUnchanged, 11);
    CHECK(begin(store, "mixed parent/Long File Name.txt", "change", 12) == storageConflict, 12);
    CHECK(contents(cards[0], full, "old"), 13);
    /* Simulate a parent renamed on the card after tracking the old spelling. */
    const Char *alias = "mixed parent/Long File Name.txt";
    CatalogBaseline prior;
    Boolean tracked;
    CHECK(catalog_read(store, file, &prior, &tracked) == errNone && tracked &&
          storage_track_local(store, alias, prior.version, prior.digest) == storageOk, 136);
    CHECK(storage_delete_received(store, alias) == storageConflict &&
          contents(cards[0], full, "old"), 137);
    CHECK(storage_delete_received(store, "absent/old.txt") == storageOk, 138);

    CHECK(begin(store, file, "interrupted", 12) == storageOk, 14);
    CHECK(FtrSet(PROBE_CREATOR, PROBE_FAIL, FAIL_PAYLOAD_INSTALL) == errNone, 29);
    CHECK(storage_file_finish(store) == storageRecoveryNeeded, 15);
    storage_close(store);
    CHECK(storage_open(store, PROBE_DESTINATION, &binding) == storageOk, 16);
    CHECK(contents(cards[0], full, "old"), 17);

    CHECK(begin(store, file, "new", 13) == storageOk, 18);
    CHECK(FtrSet(PROBE_CREATOR, PROBE_FAIL, 2) == errNone, 34);
    CHECK(storage_file_finish(store) == storageRecoveryNeeded, 19);
    storage_close(store);
    CHECK(storage_open(store, PROBE_DESTINATION, &binding) == storageOk, 35);
    CHECK(contents(cards[0], full, "new"), 20);
    CHECK(VFSFileOpen(cards[0], full, vfsModeWrite | vfsModeTruncate, &fd) == errNone, 21);
    CHECK(finish_handle(fd, write_exact(fd, "edited", 6)) == errNone, 22);
    CHECK(begin(store, file, "new", 13) == storageConflict, 23);
    CHECK(contents(cards[0], full, "edited"), 24);

    Sha256 hash;
    UInt8 expectedBlock[STORAGE_DIGEST_SIZE], response[3];
    sha256_init(&hash);
    sha256_update(&hash, "dit", 3);
    sha256_final(&hash, expectedBlock);
    FileRef verified = storage_open_verified_block(store, file, 1, sizeof(response), expectedBlock);
    CHECK(verified && read_exact(verified, response, sizeof(response)) == errNone &&
          MemCmp(response, "dit", sizeof(response)) == 0, 40);
    VFSFileClose(verified);
    CHECK(!storage_open_verified_block(store, file, 0, sizeof(response), expectedBlock), 41);
    CHECK(!storage_open_verified_block(store, "mixed parent/Long File Name.txt",
          1, sizeof(response), expectedBlock), 42);

    /* Feed fragmented writes to the staging digest as TLS would. Offset the
     * input so the ARMlet also sees a block at an odd memory address. */
    Char data[260];
    Char *large = data + 1;
    UInt8 version[32], expected[32], actualBlock[32];
    Sha256 portable, block;
    CatalogBaseline installed;
    Boolean found;
    data[0] = 'Z';
    for (UInt16 i = 0; i < sizeof(data) - 2; ++i) large[i] = 'a' + i % 26;
    large[sizeof(data) - 2] = '\0';
    const UInt16 lengths[] = {0, 55, 56, 63, 64, 257};
    PalmSha256 portableOnly = {0};
    CHECK(store->nativeHash.entry, 83);
    for (UInt16 skew = 0; skew < 4; ++skew) {
        for (UInt16 i = 0; i < sizeof(lengths) / sizeof(lengths[0]); ++i) {
            sha256_init(&portable);
            sha256_update(&portable, data + skew, lengths[i]);
            sha256_final(&portable, expected);
            palm_sha256_digest(&store->nativeHash, data + skew, lengths[i], actualBlock);
            CHECK(digest_equal(actualBlock, expected), 84);
            palm_sha256_digest(&portableOnly, data + skew, lengths[i], actualBlock);
            CHECK(digest_equal(actualBlock, expected), 85);
        }
    }
    MemSet(version, sizeof(version), 15);
    CHECK(storage_file_begin(store, "checked.txt", StrLen(large), version, true, 0) == storageOk, 36);
    /* Start the block digest after an earlier 64-byte write. Its buffer
     * aligns with the file digest, but its chaining state differs. */
    CHECK(storage_file_write(store, large, 64, NULL) == storageOk, 43);
    storage_file_prefix_digest(store, actualBlock);
    sha256_init(&portable);
    sha256_update(&portable, large, 64);
    sha256_final(&portable, expected);
    CHECK(digest_equal(actualBlock, expected), 48);
    sha256_init(&block);
    CHECK(storage_file_write(store, large + 64, 13, &block) == storageOk, 44);
    /* The next fragment completes just the buffered block. */
    CHECK(storage_file_write(store, large + 77, 51, &block) == storageOk, 45);
    CHECK(storage_file_write(store, large + 128, StrLen(large) - 128, &block) == storageOk, 49);
    CHECK(storage_file_finish(store) == storageOk, 37);
    sha256_init(&portable);
    sha256_update(&portable, large, StrLen(large));
    sha256_final(&portable, expected);
    CHECK(catalog_read(store, "checked.txt", &installed, &found) == errNone && found &&
          digest_equal(installed.digest, expected), 46);
    sha256_init(&portable);
    sha256_update(&portable, large + 64, StrLen(large) - 64);
    sha256_final(&portable, expected);
    sha256_final(&block, actualBlock);
    CHECK(digest_equal(actualBlock, expected), 47);

    /* Equal buffered lengths do not imply equal prefix bytes. */
    Sha256 other;
    sha256_init(&block);
    sha256_init(&other);
    sha256_update(&block, "a", 1);
    sha256_update(&other, "b", 1);
    palm_sha256_update_pair(&store->nativeHash, &block, &other, large, 63);
    sha256_final(&block, actualBlock);
    sha256_init(&portable);
    sha256_update(&portable, "a", 1);
    sha256_update(&portable, large, 63);
    sha256_final(&portable, expected);
    CHECK(digest_equal(actualBlock, expected), 50);
    sha256_final(&other, actualBlock);
    sha256_init(&portable);
    sha256_update(&portable, "b", 1);
    sha256_update(&portable, large, 63);
    sha256_final(&portable, expected);
    CHECK(digest_equal(actualBlock, expected), 51);

    /* A same-length edit must still be detected before replacing the file. */
    CHECK(begin(store, "checked.txt", large, 15) == storageUnchanged, 38);
    /* A tombstone supersedes the catalog, even for identical local bytes. */
    CHECK(storage_file_begin(store, "checked.txt", StrLen(large), version, true, 0) ==
          storageConflict && !store->previous && !store->stageStarted, 150);
    CHECK(storage_scanned_unchanged(store, "checked.txt", StrLen(large)) &&
          !storage_scanned_unchanged(store, "checked.txt", StrLen(large) + 1) &&
          !store->previous && !store->stageStarted, 71);
    CHECK(VFSFileOpen(cards[0], "/" PROBE_DESTINATION "/checked.txt", vfsModeWrite, &fd) == errNone, 39);
    CHECK(finish_handle(fd, write_exact(fd, "b", 1)) == errNone, 40);
    CHECK(begin(store, "checked.txt", large, 15) == storageConflict, 41);
    /* Applying a different peer version still verifies the existing bytes. */
    MemSet(version, sizeof(version), 16);
    CHECK(storage_file_begin(store, "checked.txt", StrLen(large), version, false, StrLen(large)) ==
          storageChecking, 72);
    UInt8 checkBuffer[sizeof(data)];
    CHECK(storage_file_prepare_step(store, checkBuffer, sizeof(checkBuffer)) ==
          storageConflict && !store->stageStarted, 73);

    storage_cache_catalog(store, true);
    CHECK(store->scanCache, 74);
    const Char *cached = "cached.txt", *neighbor = "cached-1.txt";
    CHECK(catalog_bucket(store, cached) == catalog_bucket(store, neighbor), 75);
    CHECK(catalog_read(store, cached, &installed, &found) == errNone && !found, 76);
    CHECK(storage_track_local(store, neighbor, version, expected) == storageOk &&
          storage_track_local(store, cached, version, expected) == storageOk, 77);
    for (UInt16 i = 0; i < 6; ++i)
        CHECK(storage_track_local(store, cached, version, expected) == storageOk, 86);
    CHECK(catalog_read(store, cached, &installed, &found) == errNone && found &&
          digest_equal(installed.version, version), 78);
    UInt16 cachedBytes = store->scanCache->used;
    MemSet(version, sizeof(version), 17);
    CHECK(storage_track_local(store, cached, version, expected) == storageOk, 80);
    CHECK(store->scanCache->used == cachedBytes &&
          store->scanCache->heads[catalog_bucket(store, cached)] > 1, 117);
    CHECK(catalog_read(store, cached, &installed, &found) == errNone && found &&
          digest_equal(installed.version, version), 81);
    MemSet(version, sizeof(version), 16);
    CHECK(catalog_read(store, neighbor, &installed, &found) == errNone && found &&
          digest_equal(installed.version, version), 79);
    store->scanCache->used = ((catalogPages - 1U) << pageShift) + (STORAGE_SCAN_CACHE_SIZE >> 2);
    CHECK(catalog_read(store, "checked.txt", &installed, &found) == errNone && found &&
          !store->scanCache->heads[catalog_bucket(store, "checked.txt")], 82);
    /* A failed fill must not retry allocation for each subsequent path.
     * Existing buckets stay usable, even when the cache is full. */
    store->scanCache->used = cachedBytes;
    CHECK(!catalog_read(store, "checked.txt", &installed, &found) && found &&
          store->scanCache->used == cachedBytes &&
          !catalog_read(store, neighbor, &installed, &found) && found &&
          digest_equal(installed.version, version), 412);

    /* Keep complete records before a torn append, then reject a full bad row. */
    Char bucket[INTERNAL_PATH_SIZE];
    catalog_path(store, bucket, catalog_bucket(store, cached));
    UInt32 end, position;
    CatalogRow bad;
    CHECK(VFSFileOpen(cards[0], bucket, vfsModeReadWrite, &fd) == errNone &&
          !VFSFileSize(fd, &end) && end >= 9 * sizeof(bad) && !(end % sizeof(bad)) &&
          read_exact(fd, &bad, sizeof(bad)) == errNone, 100);
    bad.hash[0] ^= 1;
    Err seek = VFSFileSeek(fd, vfsOriginBeginning, end);
    CHECK((seek == errNone || seek == vfsErrFileEOF) &&
          VFSFileTell(fd, &position) == errNone && position == end, 101);
    CHECK(finish_handle(fd, write_exact(fd, &bad, sizeof(bad) - 1)) == errNone, 102);
    storage_cache_catalog(store, false);
    CHECK(catalog_read(store, cached, &installed, &found) == errNone && found &&
          installed.version[0] == 17, 103);
    storage_cache_catalog(store, true);
    CHECK(store->scanCache && catalog_read(store, cached, &installed, &found) == errNone &&
          found && installed.version[0] == 17, 104);
    /* Rebuilding the bucket must use the same space as live updates, even
     * when earlier fixtures share the bucket on a smaller catalog layout. */
    CHECK(store->scanCache->used == cachedBytes &&
          catalog_read(store, neighbor, &installed, &found) == errNone &&
          found && installed.version[0] == 16, 139);
    /* A forced lookup must issue a multi-row read even with a warm cache.
     * The hook fires only for a batch, and leaves the next row incomplete. */
    CHECK(!FtrSet(PROBE_CREATOR, PROBE_FAIL, SHORT_CATALOG_BATCH) &&
          !lookup_bucket(store, NULL, cached, &installed, &found) && found &&
          installed.version[0] == 17 && store->scanCache->used == cachedBytes &&
          FtrGet(PROBE_CREATOR, PROBE_FAIL, &position) != errNone, 380);
    CHECK(VFSFileOpen(cards[0], bucket, vfsModeWrite, &fd) == errNone &&
          VFSFileSeek(fd, vfsOriginBeginning, end) == errNone, 105);
    CHECK(finish_handle(fd, write_exact(fd, &bad, sizeof(bad))) == errNone, 106);
    /* The cache still contains a valid baseline. A replacement must reject
     * the later corrupt row before staging anything over the current file. */
    CHECK(!write_new(cards[0], PROBE_ROOT("cached.txt"), "keep", 4) &&
          storage_file_begin(store, cached, 4, version, false, 0) == storageRecoveryNeeded &&
          !store->stageStarted && contents(cards[0], PROBE_ROOT("cached.txt"), "keep") &&
          !VFSFileDelete(cards[0], PROBE_ROOT("cached.txt")), 381);
    storage_cache_catalog(store, true);
    CHECK(store->scanCache && catalog_read(store, cached, &installed, &found) == vfsErrBadData &&
          !store->scanCache->used && !store->scanCache->heads[catalog_bucket(store, cached)], 107);

    scope[0] = 42;
    CHECK(storage_bind(cards[0], PROBE_DESTINATION, scope, false, &second) == storageOverlap, 25);
    CHECK(begin(store, "cancelled.txt", "partial", 14) == storageOk, 26);
    storage_file_abort(store);
    CHECK(begin(store, "cancelled.txt", "partial", 14) == storageOk, 27);
    storage_file_abort(store);
    storage_on_unmount(store, cards[0]);
    CHECK(storage_spool_open(store, &fd) == storageNoCard && !store->scanCache, 28);

    /* Reject unknown markers. Reopening or rebinding an older folder
     * must preserve its original mapping. */
    CHECK(storage_bind(cards[0], "Other Share", scope, false, &second) == storageOk, 52);
    const Char *legacyMarker = "/Other Share/" MARKER;
    CHECK(change_byte(cards[0], legacyMarker, 6, '3') &&
          !storage_binding_matches(cards[0], "Other Share", &second) &&
          storage_open(store, "Other Share", &second) == storageNoCard, 411);
    CHECK(change_byte(cards[0], legacyMarker, 6, '2') &&
          storage_bind(cards[0], "Other Share", scope, false, &second) == storageOk &&
          storage_open(store, "Other Share", &second) == storageOk &&
          store->catalogMask == CATALOG_COMPACT_MASK, 108);
    CHECK(change_byte(cards[0], legacyMarker, 6, '1'), 109);
    CHECK(storage_bind(cards[0], "other share", scope, false, &second) == storageConflict, 53);
    CHECK(storage_open(store, "Other Share", &binding) == storageNoCard, 54);
    CHECK(storage_open(store, "Other Share", &second) == storageOk &&
          catalog_bucket(store, cached) == 205 && catalog_bucket(store, neighbor) == 13, 55);
    CHECK(begin(store, file, "second share", 13) == storageOk, 56);
    CHECK(storage_file_finish(store) == storageOk, 57);
    CHECK(contents(cards[0], "/Other Share/Mixed Parent/Long File Name.txt", "second share"), 58);
    CHECK(contents(cards[0], full, "edited"), 59);
    CHECK(begin(store, file, "legacy update", 14) == storageOk, 110);
    CHECK(FtrSet(PROBE_CREATOR, PROBE_FAIL, 2) == errNone &&
          storage_file_finish(store) == storageRecoveryNeeded, 111);
    storage_close(store);
    CHECK(storage_open(store, "Other Share", &second) == storageOk &&
          begin(store, file, "legacy update", 14) == storageUnchanged, 112);
    error = check_nested_destinations(cards[0], store);

done:
    FtrUnregister(PROBE_CREATOR, PROBE_FAIL);
    FtrUnregister(PROBE_CREATOR, PROBE_CLOSE_FILE);
    storage_close(store);
    MemPtrFree(store);
    return error;
}

UInt32 PilotMain(UInt16 command, void *parameters, UInt16 flags)
{
    EventType event;
    Char status[24];
    UInt16 result;
    (void)parameters;
    (void)flags;
    if (command != sysAppLaunchCmdNormalLaunch) return errNone;
    result = exercise();
    StrPrintF(status, "Storage result: %u", result);
    WinEraseWindow();
    WinDrawChars(status, StrLen(status), 4, 16);
    do {
        EvtGetEvent(&event, evtWaitForever);
        SysHandleEvent(&event);
    } while (event.eType != appStopEvent);
    return errNone;
}
