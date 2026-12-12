#ifndef PALM_SYNCTHING_STORAGE_H
#define PALM_SYNCTHING_STORAGE_H

#include <PalmOS.h>
#include <VFSMgr.h>

#include "sha256_palm.h"
#include "retention.h"

#define STORAGE_PATH_MAX 191
#define STORAGE_DEST_MAX 63
#define STORAGE_ROOT_MAX (STORAGE_DEST_MAX + 1)
#define STORAGE_BINDING_SIZE 16
#define STORAGE_DIGEST_SIZE 32
#define STORAGE_SCAN_CACHE_SIZE (48UL * 1024)
#define STORAGE_FOLDER_PAGE 6
#define STORAGE_PATCH_BLOCKS 8

/* The patch payload is this fixed 68K header, then the original bytes of
 * the selected blocks in order, then their verified replacements. */
typedef struct {
    UInt32 size, blockSize, bytes, catalogEnd, count;
    UInt32 offsets[STORAGE_PATCH_BLOCKS];
} StoragePatchPlan;

typedef enum {
    storageOk,
    storageChecking,
    storageUnchanged,
    storageConflict,
    storageUnsafePath,
    storageNoCard,
    storageFull,
    storageIo,
    storageRecoveryNeeded,
    storageMissing,
    storageAdoptionRequired,
    storageOverlap,
    storageParentMissing
} StorageResult;

typedef struct {
    UInt8 id[STORAGE_BINDING_SIZE];
} StorageBinding;

/* Scratch space for one block, independent of the file and block sizes. */
typedef struct {
    Sha256 prefix;
    Sha256 hash;
} StorageBlockCopy;

typedef struct {
    UInt16 volume;
    Char root[STORAGE_ROOT_MAX + 1];
    FileRef spool;
    FileRef file;
    FileRef previous;
    Char path[STORAGE_PATH_MAX + 1];
    UInt8 version[STORAGE_DIGEST_SIZE];
    UInt8 previousDigest[STORAGE_DIGEST_SIZE];
    UInt8 previousVersion[STORAGE_DIGEST_SIZE];
    UInt32 size;
    UInt32 written;
    UInt32 previousSize, previousOffset;
    enum { checkDone, checkOriginal, checkPrefix, checkTail } originalCheck;
    Boolean replacing;
    Boolean stageStarted;
    Boolean ownsTemporary;
    Boolean writableOriginal;
    struct StoragePatch *patch;
    Boolean allowMissing;
    Boolean rootBackupAbsent;
    UInt8 catalogMask;
    /* Root is also used while recovering an older card. The directory
     * is created lazily and one guard covers the entire writing pass. */
    enum { journalRoot, journalCreate, journalReady, journalActive, journalClean } journal;
    VersioningMode versioning;
    Sha256 digest;
    PalmSha256 nativeHash;
    struct StorageScanCache *scanCache;
#ifdef PALMSYNCTHING_BENCHMARK
    UInt32 readTicks, hashTicks, readCalls, checkBytes, reuseBytes, combinedBytes;
    UInt32 writeTicks, writeHashTicks, stagedBytes;
    UInt32 undoBytes, inplaceBytes, patchReadBytes, patchPrefixBytes;
    UInt32 journalWriteTicks, journalCheckTicks, journalRenameTicks, journalCleanupTicks;
    UInt32 catalogLookupTicks, catalogAppendTicks;
    UInt32 patchCheckTicks, patchApplyTicks, patchVerifyTicks;
    UInt32 catalogHits, catalogOpens, catalogReads, verifiedRenames, directoryProbes;
#endif
} PalmStorage;

void storage_init(PalmStorage *store);
UInt16 storage_list_cards(UInt16 *refs, UInt16 capacity);
StorageResult storage_card_label(UInt16 volume, Char *label, UInt16 length);
/* A FAT directory path relative to the volume root, excluding the root itself. */
Boolean storage_destination_valid(const Char *destination);
/* The scope must identify the local identity, peer, and folder selection. */
StorageResult storage_bind(UInt16 volume, const Char *destination,
                           const UInt8 proposedId[STORAGE_BINDING_SIZE], Boolean adopt,
                           StorageBinding *binding);
Boolean storage_binding_matches(UInt16 volume, const Char *destination,
                                const StorageBinding *binding);
/* An empty parent denotes the card root. */
StorageResult storage_list_folders(UInt16 volume, const Char *parent, UInt32 first,
                                   Char names[STORAGE_FOLDER_PAGE][STORAGE_DEST_MAX + 1],
                                   UInt16 *count, Boolean *more);
StorageResult storage_create_destination(UInt16 volume, const Char *destination);
StorageResult storage_open(PalmStorage *store, const Char *destination,
                           const StorageBinding *binding);
void storage_close(PalmStorage *store);
void storage_on_unmount(PalmStorage *store, UInt16 volume);

/* Returns a borrowed handle, owned and closed by PalmStorage. */
StorageResult storage_spool_open(PalmStorage *store, FileRef *spool);
void storage_spool_close(PalmStorage *store);
StorageResult storage_local_index(PalmStorage *store, FileRef *file);
StorageResult storage_open_directory(PalmStorage *store, const Char *relative, FileRef *file);
StorageResult storage_open_local(PalmStorage *store, const Char *relative, FileRef *file);
/* Use only at a quiescent folder boundary. Pass NULL as the digest to
 * discard incomplete output. Both finish paths close the temporary file. */
FileRef storage_compact_begin(PalmStorage *store);
StorageResult storage_compact_index(PalmStorage *store, FileRef file, Boolean local,
                                    const UInt8 *expected);
StorageResult storage_compact_catalog(PalmStorage *store);
/* Optional cache for the local scan. A miss or allocation failure reads the card. */
void storage_cache_catalog(PalmStorage *store, Boolean enable);
StorageResult storage_local_baseline(PalmStorage *store, const Char *path, UInt8 version[32],
                                     UInt8 digest[32], Boolean *found);
StorageResult storage_track_local(PalmStorage *store, const Char *path, const UInt8 version[32],
                                  const UInt8 digest[32]);
StorageResult storage_delete_received(PalmStorage *store, const Char *path);

Boolean storage_path_valid(const Char *relative);
const Char *storage_path_error(const Char *relative);
StorageResult storage_make_directory(PalmStorage *store, const Char *path);
/* Verify a block and return an exclusive read handle positioned at its offset. */
FileRef storage_open_verified_block(PalmStorage *store, const Char *path, UInt32 offset,
                                    UInt32 size, const UInt8 hash[32]);
/* Use only for an exact path, size, and peer version verified in this pass.
 * Reopen the file to confirm that it is still a regular file of that size. */
Boolean storage_scanned_unchanged(PalmStorage *store, const Char *path, UInt32 size);
/* The remote version represents the ordered block hashes. The caller checks
 * block integrity before calling storage_file_finish. After a recorded
 * deletion, expectAbsent protects newly recreated local files. Pass the
 * first block length to allow verification during reuse, or zero to
 * complete the entire check through storage_file_prepare_step first. */
StorageResult storage_file_begin(PalmStorage *store, const Char *path, UInt32 size,
                                 const UInt8 version[STORAGE_DIGEST_SIZE], Boolean expectAbsent,
                                 UInt32 firstBlockSize);
/* Call once per event-loop slice while the previous call returns storageChecking. */
StorageResult storage_file_prepare_step(PalmStorage *store, UInt8 *buffer, UInt16 capacity);
/* Optional after begin, before the first read. A declined plan leaves the
 * normal copy path intact. A selected plan returns storageChecking. */
StorageResult storage_patch_begin(PalmStorage *store, StoragePatchPlan *plan);
StorageResult storage_patch_finish_step(PalmStorage *store, UInt8 *buffer, UInt16 capacity);
/* Read at most one slice from the exclusively open original. Pass NULL for
 * expected at block start to skip a known mismatch. Repeat with the same
 * block and scratch on storageChecking. Only storageMissing authorizes a
 * peer request. A late local edit returns storageConflict. */
StorageResult storage_file_reuse_step(PalmStorage *store, StorageBlockCopy *copy,
                                      UInt32 offset, UInt32 size, const UInt8 expected[32],
                                      UInt8 *buffer, UInt16 capacity);
/* Also update the optional caller-owned block hash after a successful write. */
StorageResult storage_file_write(PalmStorage *store, const void *data, UInt32 length,
                                 Sha256 *blockHash);
/* Finalize a snapshot of the staged file's digest without ending the stream. */
void storage_file_prefix_digest(const PalmStorage *store, UInt8 digest[STORAGE_DIGEST_SIZE]);
StorageResult storage_file_finish(PalmStorage *store);
/* Browse on the bound card. A zero cursor starts at the newest version. */
StorageResult storage_version_find(PalmStorage *store, const Char *relative,
                                   UInt32 before, UInt32 *stamp);
StorageResult storage_version_restore(PalmStorage *store, const Char *relative,
                                      UInt32 stamp, const Char *copy);
void storage_file_abort(PalmStorage *store);
const Char *storage_error_text(StorageResult result);

#endif
