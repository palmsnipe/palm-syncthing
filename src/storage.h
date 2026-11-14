#ifndef PALM_SYNCTHING_STORAGE_H
#define PALM_SYNCTHING_STORAGE_H

#include <PalmOS.h>
#include <VFSMgr.h>

#include "sha256_palm.h"

#define STORAGE_PATH_MAX 191
#define STORAGE_DEST_MAX 63
#define STORAGE_ROOT_MAX (STORAGE_DEST_MAX + 1)
#define STORAGE_LEGACY_DEST "PalmSyncthing"
#define STORAGE_BINDING_SIZE 16
#define STORAGE_DIGEST_SIZE 32

typedef enum {
    storageOk,
    storageChecking,
    storageUnchanged,
    storageConflict,
    storageUnsafePath,
    storageNoCard,
    storageFull,
    storageIo,
    storageRecoveryNeeded
} StorageResult;

typedef struct {
    UInt8 id[STORAGE_BINDING_SIZE];
} StorageBinding;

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
    UInt32 remainingToCheck;
    Boolean replacing;
    Boolean stageStarted;
    Boolean ownsTemporary;
    Sha256 digest;
    PalmSha256 nativeHash;
#ifdef PALMSYNCTHING_BENCHMARK
    UInt32 readTicks, hashTicks, readCalls;
    UInt32 writeTicks, writeHashTicks;
#endif
} PalmStorage;

void storage_init(PalmStorage *store);
UInt16 storage_list_cards(UInt16 *refs, UInt16 capacity);
StorageResult storage_card_label(UInt16 volume, Char *label, UInt16 length);
/* A single FAT directory name, relative to the volume root. */
Boolean storage_destination_valid(const Char *destination);
/* The scope must identify the local identity, peer, and folder selection. */
StorageResult storage_bind(UInt16 volume, const Char *destination,
                           const UInt8 proposedId[STORAGE_BINDING_SIZE], StorageBinding *binding);
StorageResult storage_open(PalmStorage *store, const Char *destination,
                           const StorageBinding *binding);
void storage_close(PalmStorage *store);
void storage_on_unmount(PalmStorage *store, UInt16 volume);

/* Returns a borrowed handle, owned and closed by PalmStorage. */
StorageResult storage_spool_open(PalmStorage *store, FileRef *spool);
void storage_spool_close(PalmStorage *store);

Boolean storage_path_valid(const Char *relative);
StorageResult storage_make_directory(PalmStorage *store, const Char *path);
/* Verify a block and return an exclusive read handle positioned at its offset. */
FileRef storage_open_verified_block(PalmStorage *store, const Char *path, UInt32 offset,
                                    UInt32 size, const UInt8 hash[32]);
/* The remote version represents the ordered block hashes. The caller checks
 * block integrity before calling storage_file_finish. */
StorageResult storage_file_begin(PalmStorage *store, const Char *path, UInt32 size,
                                 const UInt8 version[STORAGE_DIGEST_SIZE]);
/* Call once per event-loop slice while the previous call returns storageChecking. */
StorageResult storage_file_prepare_step(PalmStorage *store);
/* Also update the optional caller-owned block hash after a successful write. */
StorageResult storage_file_write(PalmStorage *store, const void *data, UInt32 length,
                                 Sha256 *blockHash);
/* Finalize a snapshot of the staged file's digest without ending the stream. */
void storage_file_prefix_digest(const PalmStorage *store, UInt8 digest[STORAGE_DIGEST_SIZE]);
StorageResult storage_file_finish(PalmStorage *store);
void storage_file_abort(PalmStorage *store);
const Char *storage_error_text(StorageResult result);

#endif
