#include "job.h"
#include "bep.h"
#include "manifest.h"
#include "manifest_compact.h"
#include "scan_cache.h"
#include "resource.h"
#include <NetMgr.h>

#define RX_SIZE 4096
#define RX_RECORD_SIZE 16384
#define RX_HEAP_RESERVE (64UL * 1024)
#define TX_SIZE 2048
#define PALM_UNIX_EPOCH 2082844800UL
#define LOCAL_INDEX_ID UINT64_C(0x5053594e434c4f43)
#define LOCAL_SCAN_DEPTH ((STORAGE_PATH_MAX + 1) / 2)

_Static_assert(BEP_BLOCK_MIN % RX_RECORD_SIZE == 0 && BEP_BLOCK_MIN % RX_SIZE == 0,
    "SD read slices must not cross local index block boundaries");

typedef enum {
    JOB_CONNECT, JOB_CONNECTING, JOB_TLS, JOB_HANDSHAKE, JOB_BEP, JOB_CLOSING
} JobState;

typedef struct {
    BepClusterFolder info;
    Boolean seen, offered, shared, pending, receivedIndex;
    UInt32 appliedEnd, appliedEntries;
    uint64_t peerIndexId, peerSequence;
    UInt32 sequence;
} RemoteFolder;

typedef struct {
    Manifest manifest;
    FileRef file;
    FileRef directories[LOCAL_SCAN_DEPTH];
    UInt32 iterators[LOCAL_SCAN_DEPTH];
    UInt8 lengths[LOCAL_SCAN_DEPTH];
    UInt16 depth;
    UInt32 size, offset, scannedFiles, initialLocalEnd, initialPeerEnd;
    uint64_t sequence;
    Boolean done, sendingLocal, replay, deletionsChecked;
    FileRef input;
    Sha256 hash;
    UInt32 hashed;
    Sha256 content;
    UInt8 digest[32], baselineDigest[32], baselineVersion[32];
    Boolean hasBaseline;
    UInt32 matchingPeer, localEntries;
    UInt16 occupiedSlots;
    Boolean matchingLocal;
    enum { scanFull, scanCheck, scanBlocks } hashMode;
    Char path[STORAGE_PATH_MAX + 1];
    ScanOffsets *scanOffsets;
} LocalScan;

typedef struct {
    PalmStorage storage;
    Manifest manifest;
    LocalScan local;
    const Char *error;
    Int16 detail;
    UInt32 since;
    Boolean started, done, indexed, alreadyInstalled, firstPass;
    UInt32 applyEnd, through;
    ManifestEntry entry;
    BepBlock block;
    ManifestBlocks previousBlocks;
    StorageBlockCopy blockCopy;
    Sha256 blockList;
    UInt32 blockNumber, blockReceived, advertisedBlocks;
    Boolean preparing, downloading, copying, readyToPublish, publishing, removed;
    UInt32 entries, processed;
    Char lastDownloaded[BEP_PATH_MAX + 1];
    UInt32 downloaded, unchanged, skipped, conflicts;
    UInt32 uploads;
    UInt32 unsafePaths, caseCollisions, symlinks, tooLarge, invalidFiles, changedRemote;
    Char issuePaths[232];
    UInt16 namedIssues;
#ifdef PALMSYNCTHING_BENCHMARK
    UInt32 indexDone, blocks, checkEventTicks;
    UInt32 downloadEventTicks, downloadReadTicks, publishTicks;
    UInt32 fileReadyEventTicks, fileBlockedEventTicks, fileTlsStalls;
    UInt32 downloadReadCalls;
    UInt32 scanTicks, scanReadTicks, scanHashTicks, scanStageTicks, scanCompareTicks;
    UInt32 scanReads, scanBytes, scanIndexTicks, deferredBytes, scanBlockBytes, knownChangedBytes;
    UInt32 localOpenTicks, deleteTicks, replayTicks, applyTicks, fileBeginTicks;
    uint64_t bytes;
#endif
} FolderTransfer;

struct SyncJob {
    const SyncSettings *settings;
    const SyncIdentity *identity;
    SyncRandom tls;
    UInt16 net;
    Boolean netLoaded, netOpen;
    NetSocketRef socket;
    UInt32 session;
    uint64_t indexId;
    JobState state;
    UInt32 since, lastRx, lastTx, responseSince, lastPoll;
    Int32 timeout;
    const Char *error;
    UInt16 tlsStatus;
    Int16 detail;
    UInt16 tlsNetError;
    UInt32 tcpTicks, tlsStartDelay, tlsOpenTicks, tlsLoadTicks, tlsElapsedTicks;
    Boolean stop, finish, configured, presence, keepOpen;
    Boolean waitingForTls, labelsChanged;
    UInt16 offerCount;
    SyncFolderOffer *offers;
    const SyncFolder *folders;
    UInt16 count, active;
    RemoteFolder remote[SYNC_MAX_FOLDERS];
    FolderTransfer transfer;
    PalmStorage indexStorage;
    Manifest indexManifest;
    /* Between index updates, a burst of requests for one idle folder
     * can borrow indexStorage/indexManifest and keep both indexes open. */
    Manifest servedLocal;
    UInt32 servedAt;
    UInt16 serving; /* folder + 1 */
    Manifest *incoming;
    UInt16 indexFolder;
    uint64_t batchSequence;
    Boolean readIndex, scanLocal, fullPass;
    BepParser parser;
    CodeSegments code;
    UInt32 request, requestId;
    Char peerName[BEP_DEVICE_NAME_MAX + 1];
#ifdef PALMSYNCTHING_BENCHMARK
    UInt32 started, tlsStarted, tlsDone;
    PalmTlsSessionProfile beforeFolder;
#endif
    UInt16 txAt, txEnd;
    UInt8 tx[TX_SIZE];
    UInt8 rx[RX_SIZE];
    UInt8 *recordRx;
    FileRef responseFile;
    UInt32 responseSize, lastServed;
    UInt16 responseVolume, responseAt, responseEnd;
    Boolean triedRecordRx;
    ManifestLinks *manifestLinks;
    UInt32 lastOffer;
};

static void CloseLocal(LocalScan *scan)
{
    if (scan->input) VFSFileClose(scan->input);
    while (scan->depth) VFSFileClose(scan->directories[--scan->depth]);
    if (scan->file) VFSFileClose(scan->file);
    if (scan->scanOffsets) MemPtrFree(scan->scanOffsets);
    scan->scanOffsets = NULL;
    scan->input = scan->file = vfsInvalidFileRef;
}

void sync_close_random(SyncRandom *tls)
{
    if (tls->open) PalmTlsLibClose(tls->ref);
    if (tls->loaded) SysLibRemove(tls->ref);
    MemSet(tls, sizeof(*tls), 0);
}

static const Char *TlsOpen(SyncRandom *tls, UInt32 *caps)
{
    Err error = SysLibFind(PALM_TLS_LIB_NAME, &tls->ref);
    if (error != errNone) {
        error = SysLibLoad(sysFileTLibrary, PALM_TLS_LIB_CREATOR, &tls->ref);
        if (error != errNone) return "Install the PalmTLS ARM PRC.";
        tls->loaded = true;
    }
    if (PalmTlsLibOpen(tls->ref) != errNone) {
        sync_close_random(tls);
        return "PalmTLS could not open.";
    }
    tls->open = true;
    if (PalmTlsLibGetCapabilities(tls->ref, caps) != errNone ||
        (*caps & (PALM_TLS_CAP_PINNED_CLIENT | PALM_TLS_CAP_COOPERATIVE_IO)) !=
        (PALM_TLS_CAP_PINNED_CLIENT | PALM_TLS_CAP_COOPERATIVE_IO)) {
        sync_close_random(tls);
        return "Install a PalmTLS build with pinned client support.";
    }
    return NULL;
}

static const Char *RandomError(Boolean qualifiedOnly)
{
    return qualifiedOnly ? "No alternate TLS random source.\nAllow stylus seed in Settings." :
        syncRandomNeeded;
}

static const Char *TestRandomError(UInt32 caps)
{
#ifndef PALMSYNCTHING_EMULATOR_TEST
    if (caps & PALM_TLS_CAP_TEST_RANDOM)
        return "Install a release PalmTLS build.";
#else
    (void)caps;
#endif
    return NULL;
}

static const Char *OpenForPairing(SyncRandom *tls, Boolean qualifiedOnly)
{
    UInt32 caps = 0;
    const Char *error = TlsOpen(tls, &caps);
    if (error) return error;
    UInt32 randomCaps = PALM_TLS_CAP_QUALIFIED_RANDOM;
    if (!qualifiedOnly) randomCaps |= PALM_TLS_CAP_STYLUS_RANDOM;
#ifdef PALMSYNCTHING_EMULATOR_TEST
    randomCaps |= PALM_TLS_CAP_TEST_RANDOM;
#endif
    if (!(caps & randomCaps)) {
        sync_close_random(tls);
        error = TestRandomError(caps);
        return error ? error : RandomError(qualifiedOnly);
    }
    return NULL;
}

const Char syncRandomNeeded[] = "Collect stylus input in Settings first.";

const Char *sync_seed_random(SyncRandom *tls, const PalmTlsStylusSample *samples,
                            UInt16 count)
{
    UInt32 caps = 0;
    Boolean wasOpen = tls->open;
    if (wasOpen) {
        if (PalmTlsLibGetCapabilities(tls->ref, &caps) != errNone)
            return "Could not read PalmTLS capabilities.";
    } else {
        const Char *error = TlsOpen(tls, &caps);
        if (error) return error;
    }
    const Char *error = TestRandomError(caps);
    if (!error) {
        UInt16 status;
        if (!(caps & PALM_TLS_CAP_STYLUS_SEED))
            error = "Install PalmTLS with stylus support.";
        else if (PalmTlsLibSeedFromStylus(tls->ref, samples, count, &status) != errNone)
            error = "PalmTLS could not accept the seed.";
        else if (status == palmTlsStatusRandomUnavailable)
            error = "PalmTLS could not keep the stylus seed.";
        else if (status != palmTlsStatusOk)
            error = "Try again and vary your drawing.";
        else if (PalmTlsLibGetCapabilities(tls->ref, &caps) != errNone ||
                 !(caps & PALM_TLS_CAP_STYLUS_RANDOM))
            error = "PalmTLS did not make the seed available for sync.";
    }
    if (error && !wasOpen) sync_close_random(tls);
    return error;
}

const Char *sync_generate_identity(SyncIdentity *identity)
{
    SyncRandom tls = {0};
    const Char *error = OpenForPairing(&tls, false);
    if (error) return error;
    PalmTlsIdentityParams params = {
        .structSize = sizeof(params), .commonNameP = "syncthing",
        .certificateP = identity->certificate,
        .certificateCapacity = sizeof(identity->certificate),
        .privateKeyP = identity->privateKey,
        .privateKeyCapacity = sizeof(identity->privateKey)
    };
    PalmTlsIdentityResult result = { .structSize = sizeof(result) };
    Err call = PalmTlsLibGenerateIdentity(tls.ref, &params, &result);
    sync_close_random(&tls);
    if (call != errNone || result.status != palmTlsStatusOk ||
        !result.certificateLength || result.certificateLength > sizeof(identity->certificate) ||
        !result.privateKeyLength || result.privateKeyLength > sizeof(identity->privateKey)) {
        MemSet(identity, sizeof(*identity), 0);
        return result.status == palmTlsStatusRandomUnavailable ?
            syncRandomNeeded : "Could not generate Palm identity.";
    }
    identity->certificateLength = result.certificateLength;
    identity->privateKeyLength = result.privateKeyLength;
    MemMove(identity->fingerprint, result.fingerprint, sizeof(identity->fingerprint));
    return NULL;
}

static Boolean Expired(UInt32 start, UInt32 seconds)
{
    return (UInt32)(TimGetTicks() - start) >= seconds * SysTicksPerSecond();
}

static Boolean __attribute__((noinline)) Fail(SyncJob *job, const Char *error, Int16 detail)
{
    job->error = error;
    job->detail = detail;
    job->finish = true;
    return false;
}

/* A folder failure leaves TLS usable. Finish the folder after any outstanding
 * response has been consumed, with no further writes to its files. */
static Boolean __attribute__((noinline)) FolderFail(SyncJob *job, const Char *error, Int16 detail)
{
    if (!job->transfer.error) {
        job->transfer.error = error;
        job->transfer.detail = detail;
    }
    return true;
}

static UInt8 *TxSpace(SyncJob *job, UInt16 *available)
{
    if (job->txAt) {
        job->txEnd -= job->txAt;
        MemMove(job->tx, job->tx + job->txAt, job->txEnd);
        job->txAt = 0;
    }
    *available = sizeof(job->tx) - job->txEnd;
    return job->tx + job->txEnd;
}

static Boolean Queue(SyncJob *job, UInt16 length)
{
    if (!length) return Fail(job, "Could not queue a Syncthing message.", 0);
    job->txEnd += length;
    return true;
}

static Boolean QueueCluster(SyncJob *job)
{
    BepClusterEntry entries[SYNC_MAX_FOLDERS];
    UInt16 count = 0;
    for (UInt16 i = 0; i < job->count; ++i) {
        const RemoteFolder *remote = &job->remote[i];
        if (!remote->shared) continue;
        entries[count++] = (BepClusterEntry){job->folders[i].id,
            job->indexId, remote->sequence, remote->peerIndexId, remote->peerSequence};
    }
    UInt16 capacity;
    UInt8 *out = TxSpace(job, &capacity);
    return Queue(job, BEP_CALL(job, bep_encode_cluster_folders)(out, capacity, entries, count,
        job->identity->fingerprint, job->settings->peer));
}

static Boolean Advertise(SyncJob *job)
{
#ifdef PALMSYNCTHING_BENCHMARK
    return true;
#else
    FolderTransfer *transfer = &job->transfer;
    const ManifestEntry *entry = &transfer->entry;
    if (!job->indexId || !entry->file.version_len) return true;
    Manifest *source = transfer->local.sendingLocal ? &transfer->local.manifest :
        &transfer->manifest;
    UInt32 blockBytes = 0;
    UInt8 encoded[BEP_INDEX_BLOCK_BYTES];
    for (UInt32 i = 0; i < entry->blocks; ++i) {
        BepBlock block;
        if (!SD_CALL(job, manifest_block)(source, i, &block))
            return FolderFail(job, "Could not read the SD index.", 0);
        UInt16 size = BEP_CALL(job, bep_encode_index_block)(encoded, sizeof(encoded), &block);
        if (!size) return FolderFail(job, "Could not advertise the file.", 0);
        blockBytes += size;
    }
    RemoteFolder *remote = &job->remote[job->active];
    UInt16 capacity;
    UInt8 *out = TxSpace(job, &capacity);
    UInt16 frame = BEP_CALL(job, bep_encode_installed)(out, capacity, job->folders[job->active].id,
        &entry->file, blockBytes, remote->sequence + 1);
    if (!frame) return FolderFail(job, "Could not advertise the file.", 0);
    if (!SD_CALL(job, manifest_advertise)(source, job->indexId))
        return FolderFail(job, "Could not mark the verified SD file.", 0);
    transfer->advertisedBlocks = entry->blocks;
    /* Keep the one-block case in a single TLS write. The size pass already
     * read and encoded the entire block list for these files. */
    if (entry->blocks == 1 && blockBytes <= capacity - frame) {
        MemMove(out + frame, encoded, blockBytes);
        frame += blockBytes;
        transfer->advertisedBlocks = 0;
    }
    ++remote->sequence;
    return Queue(job, frame);
#endif
}

/* Keep the version of a file the Palm actually installed. Flag private
 * baseline entries so replay cannot publish them as Palm changes. */
static Boolean RememberInstalled(SyncJob *job)
{
    FolderTransfer *transfer = &job->transfer;
    LocalScan *scan = &transfer->local;
    if (transfer->alreadyInstalled || job->folders[job->active].direction != SYNC_SEND_RECEIVE ||
        transfer->entry.file.type != BEP_REGULAR || !transfer->entry.file.version_len)
        return true;
    ManifestEntry prior;
    Boolean found;
    if (!SD_CALL(job, manifest_find_checked)(&scan->manifest, transfer->entry.file.name, &prior, &found))
        return FolderFail(job, "Could not read the Palm file index.", 0);
    if (found && BEP_CALL(job, bep_version_compare)(&prior.file, &transfer->entry.file) ==
        BEP_VERSION_EQUAL) return true;
    BepFile installed = transfer->entry.file;
    installed.sequence = scan->sequence + 1;
    installed.invalid = 1;
    SD_CALL(job, manifest_begin_file)(&scan->manifest);
    if (!SD_CALL(job, manifest_end_file)(&scan->manifest, &installed) ||
        !SD_CALL(job, manifest_checkpoint)(&scan->manifest, LOCAL_INDEX_ID, installed.sequence))
        return FolderFail(job, "Could not save the Palm file index.", 0);
    scan->sequence = installed.sequence;
    return true;
}

static void CloseServing(SyncJob *job)
{
    if (!job->serving) return;
    if (job->servedLocal.file) VFSFileClose(job->servedLocal.file);
    job->servedLocal.file = vfsInvalidFileRef;
    SD_CALL(job, storage_close)(&job->indexStorage);
    job->serving = 0;
}

static Boolean ReadVerified(SyncJob *job, const BepIncomingRequest *request)
{
#ifdef PALMSYNCTHING_BENCHMARK
    return false;
#else
    if (job->readIndex || !request->folder_valid || !request->name_valid ||
        !request->hash_valid || request->from_temporary || !request->size ||
        request->size > BEP_BLOCK_MAX || !SD_CALL(job, storage_path_valid)(request->name)) return false;
    for (UInt16 i = 0; i < job->count; ++i) {
        const SyncFolder *folder = &job->folders[i];
        const RemoteFolder *remote = &job->remote[i];
        if (!remote->shared || !remote->offered || !remote->sequence ||
            StrCompare(request->folder, folder->id) != 0) continue;
        FolderTransfer *transfer = &job->transfer;
        PalmStorage *storage = &transfer->storage;
        Manifest *manifest = &transfer->manifest;
        Boolean idle = i != job->active || !transfer->started;
        if (!idle && transfer->removed) return false;
        if (idle) {
            job->servedAt = TimGetTicks();
            storage = &job->indexStorage;
            manifest = &job->indexManifest;
            if (job->serving != i + 1) {
                CloseServing(job);
                job->serving = i + 1;
                FileRef file;
                uint64_t sequence;
                UInt32 entries;
                if (SD_CALL(job, storage_open)(storage, folder->destination, folder->binding) != storageOk ||
                    SD_CALL(job, storage_spool_open)(storage, &file) != storageOk ||
                    !SD_CALL(job, manifest_open)(manifest, file, remote->peerIndexId, remote->peerSequence,
                        &sequence, &entries, NULL) || sequence != remote->peerSequence) {
                    CloseServing(job);
                    return false;
                }
            }
        }
        ManifestEntry entry;
        BepBlock block;
        FileRef localFile = vfsInvalidFileRef;
        Manifest localManifest;
        if (folder->direction == SYNC_SEND_RECEIVE) {
            Manifest *local = idle ? &job->servedLocal : &transfer->local.manifest;
            if (!(idle ? local->file : transfer->local.file)) {
                uint64_t sequence;
                UInt32 entries;
                if (!idle) local = &localManifest;
                if (SD_CALL(job, storage_local_index)(storage, &localFile) != storageOk ||
                    !SD_CALL(job, manifest_open)(local, localFile, LOCAL_INDEX_ID, INT64_MAX,
                        &sequence, &entries, NULL)) {
                    local->file = vfsInvalidFileRef;
                    local = NULL;
                } else if (idle) {
                    localFile = vfsInvalidFileRef; /* CloseServing owns this handle. */
                }
            }
            UInt32 previous = local ? local->current : 0;
            if (local &&
                SD_CALL(job, manifest_find_advertised)(local, request->name, &entry, job->indexId) &&
                !entry.file.deleted && request->block_no < entry.blocks &&
                SD_CALL(job, manifest_block)(local, request->block_no, &block) &&
                block.offset == request->offset && block.size == request->size &&
                MemCmp(block.hash, request->hash, sizeof(block.hash)) == 0) {
                job->responseFile = SD_CALL(job, storage_open_verified_block)(storage, request->name,
                    (UInt32)block.offset, block.size, block.hash);
                job->responseVolume = storage->volume;
            }
            if (local) local->current = previous;
            if (localFile) VFSFileClose(localFile);
            if (job->responseFile) return true;
        }
        UInt32 previous = manifest->current;
        Boolean valid =
            SD_CALL(job, manifest_find_advertised)(manifest, request->name, &entry, job->indexId) &&
            entry.usable && !entry.file.deleted &&
            entry.file.type == BEP_REGULAR && request->block_no < entry.blocks &&
            SD_CALL(job, manifest_block)(manifest, request->block_no, &block) &&
            block.offset == request->offset && block.size == request->size &&
            MemCmp(block.hash, request->hash, sizeof(block.hash)) == 0;
        if (valid) {
            job->responseFile = SD_CALL(job, storage_open_verified_block)(storage, request->name,
                (UInt32)block.offset, block.size, block.hash);
            job->responseVolume = storage->volume;
        }
        manifest->current = previous;
        return job->responseFile != vfsInvalidFileRef;
    }
    return false;
#endif
}

static Boolean FolderOffered(const BepClusterFolder *folder)
{
    return folder->has_local && folder->has_peer && !folder->paused && !folder->encrypted;
}

static void CompleteEntry(SyncJob *job)
{
    ++job->transfer.processed;
}

static void NoteIssue(FolderTransfer *transfer, const Char *reason)
{
    UInt16 len = StrLen(transfer->issuePaths);
    const UInt16 capacity = sizeof(transfer->issuePaths);
    const BepFile *file = &transfer->entry.file;
    const Char *name = file->name_valid ? file->name : "(invalid filename)";
    if (len + StrLen(reason) + StrLen(name) + 3 > capacity) return;
    if (len) transfer->issuePaths[len++] = '\n';
    StrCopy(transfer->issuePaths + len, reason);
    len += StrLen(reason);
    transfer->issuePaths[len++] = ' ';
    while (*name) {
        UInt8 ch = (UInt8)*name++;
        transfer->issuePaths[len++] = ch < 32 || ch == 127 ? '?' : ch;
    }
    transfer->issuePaths[len] = 0;
    ++transfer->namedIssues;
}

static Boolean BufferSpace(SyncJob *job, UInt32 size);

static void SetIndexed(SyncJob *job, Boolean indexed)
{
    job->transfer.indexed = indexed;
    /* A receive-only download has no local scan to warm the catalog. */
    if (indexed && job->folders[job->active].direction == SYNC_RECEIVE_ONLY &&
        job->transfer.entries >= 64 && BufferSpace(job, STORAGE_SCAN_CACHE_SIZE))
        SD_CALL(job, storage_cache_catalog)(&job->transfer.storage, true);
#ifdef PALMSYNCTHING_BENCHMARK
    if (indexed) job->transfer.indexDone = TimGetTicks();
#endif
}

static Boolean BadBlockIndex(SyncJob *job)
{
    FolderTransfer *transfer = &job->transfer;
    if (transfer->storage.spool) SD_CALL(job, manifest_discard_checkpoint)(&transfer->manifest);
    return FolderFail(job, "Invalid SD block index. File was not installed.", 0);
}

static void BlockComplete(FolderTransfer *transfer)
{
    ++transfer->blockNumber;
    transfer->readyToPublish = transfer->blockNumber == transfer->entry.blocks;
}

static Boolean FilePrepared(SyncJob *job, StorageResult result);

static Boolean NextBlock(SyncJob *job)
{
    FolderTransfer *transfer = &job->transfer;
    PalmStorage *storage = &transfer->storage;
    BepBlock *block = &transfer->block;
    if (!transfer->copying) {
        if (!SD_CALL(job, manifest_block)(&transfer->manifest, transfer->blockNumber, block))
            return FolderFail(job, "Could not read SD index.", 0);
        if (!block->hash_valid || block->offset != storage->written ||
            block->size > BEP_BLOCK_MAX || block->size > storage->size - storage->written ||
            (transfer->blockNumber + 1 == transfer->entry.blocks &&
             block->size != storage->size - storage->written))
            return BadBlockIndex(job);
        transfer->blockReceived = 0;
        if (storage->previous)
            SD_CALL(job, sha256_update)(&transfer->blockList, block->hash, sizeof(block->hash));
        if (!block->size) {
            UInt8 digest[32];
            SD_CALL(job, storage_file_prefix_digest)(storage, digest);
            if (storage->size || transfer->entry.blocks != 1 ||
                MemCmp(digest, block->hash, sizeof(digest)) != 0)
                return BadBlockIndex(job);
            BlockComplete(transfer);
            return true;
        }
    }

    if (storage->previous) {
        const UInt8 *candidate = block->hash;
        if (!storage->patch && !transfer->copying && SD_CALL(job, manifest_block_differs)(&transfer->manifest,
                &transfer->previousBlocks, transfer->blockNumber, block)) {
            candidate = NULL;
#ifdef PALMSYNCTHING_BENCHMARK
            transfer->knownChangedBytes += block->size;
#endif
        }
        StorageResult result = SD_CALL(job, storage_file_reuse_step)(storage, &transfer->blockCopy,
            (UInt32)block->offset, block->size, candidate, job->recordRx ? job->recordRx : job->rx,
            job->recordRx ? RX_RECORD_SIZE : sizeof(job->rx));
        transfer->copying = result == storageChecking;
        if (transfer->copying) return true;
        if (result == storageConflict) {
            transfer->downloading = false;
            return FilePrepared(job, result);
        }
        if (result == storageOk) {
            transfer->blockReceived = block->size;
            BlockComplete(transfer);
            return true;
        }
        if (result != storageMissing)
            return FolderFail(job, SD_CALL(job, storage_error_text)(result), 0);
#ifdef PALMSYNCTHING_BENCHMARK
        if (storage->patch) transfer->knownChangedBytes += block->size;
#endif
    }

    /* A nonmatching candidate has already been rewound to this block's start. */
    if (transfer->blockNumber || storage->patch) SD_CALL(job, sha256_init)(&transfer->blockCopy.hash);

    UInt16 capacity;
    UInt8 *out = TxSpace(job, &capacity);
    if (++job->requestId > 0x7fffffffUL) job->requestId = 1;
    if (!Queue(job, BEP_CALL(job, bep_encode_request)(out, capacity, job->requestId,
            job->folders[job->active].id, transfer->entry.file.name,
            transfer->blockNumber, &transfer->block)))
        return false;
    job->request = job->requestId;
    job->responseSince = TimGetTicks();
    return true;
}

static int ReceiveFolder(SyncJob *job, const BepSharedFolder *shared)
{
    if (job->offers && !job->configured && FolderOffered(&shared->folder) &&
        StrLen(shared->id) <= SYNC_FOLDER_MAX && job->offerCount < SYNC_MAX_OFFERS) {
        UInt16 position = job->offerCount;
        while (position && StrCompare(job->offers[position - 1].id, shared->id) > 0) --position;
        if (!position || StrCompare(job->offers[position - 1].id, shared->id) != 0) {
            if (position < job->offerCount)
                MemMove(job->offers + position + 1, job->offers + position,
                    (job->offerCount - position) * sizeof(job->offers[0]));
            StrCopy(job->offers[position].id, shared->id);
            StrCopy(job->offers[position].label, shared->folder.label);
            ++job->offerCount;
        }
    }
    for (UInt16 i = 0; i < job->count; ++i) {
        if (StrCompare(job->folders[i].id, shared->id) != 0) continue;
        RemoteFolder *remote = &job->remote[i];
        if (remote->seen) return 1;
        if (remote->shared && remote->peerIndexId != shared->folder.index_id)
            return !Fail(job, "The peer reset its folder index.", 0);
        MemMove(&remote->info, &shared->folder, sizeof(remote->info));
        remote->seen = true;
        break;
    }
    return 0;
}

static int ReceiveCluster(SyncJob *job, const BepCluster *cluster)
{
    if (cluster->secondary) return 1;
    for (UInt16 i = 0; i < job->count; ++i) {
        RemoteFolder *remote = &job->remote[i];
        if (!remote->seen) MemSet(&remote->info, sizeof(remote->info), 0);
        remote->offered = remote->seen && FolderOffered(&remote->info);
        remote->seen = false;
        if (remote->shared && !remote->offered)
            return !Fail(job, "Folder is no longer shared with this Palm.", 0);
        Char *label = job->folders[i].label;
        if (remote->offered && StrCompare(label, remote->info.label) != 0) {
            StrCopy(label, remote->info.label);
            job->labelsChanged = true;
        }
    }
    job->configured = true;
    return 0;
}

/* Stock Syncthing puts the folder ID before the entries. Open the bound
 * manifest only for that frame; the active transfer already owns its handle. */
static int IndexFolder(SyncJob *job, const BepIndex *index)
{
    if (!index->folder_seen || !index->folder_valid) return 1;
    for (UInt16 i = 0; i < job->count; ++i) {
        RemoteFolder *remote = &job->remote[i];
        const SyncFolder *folder = &job->folders[i];
        if (!remote->shared || StrCompare(index->folder, folder->id) != 0) continue;
        job->indexFolder = i;
        if (i == job->active && job->transfer.started) {
            if (!job->transfer.error) job->incoming = &job->transfer.manifest;
        } else if (job->keepOpen) {
            FileRef file;
            uint64_t saved;
            UInt32 count;
            if (SD_CALL(job, storage_open)(&job->indexStorage, folder->destination,
                    folder->binding) != storageOk ||
                SD_CALL(job, storage_spool_open)(&job->indexStorage, &file) != storageOk ||
                !SD_CALL(job, manifest_open)(&job->indexManifest, file, remote->peerIndexId,
                    remote->peerSequence, &saved, &count, NULL) ||
                saved != remote->peerSequence)
                return !Fail(job, "Could not open the SD index for an update.", 0);
            job->incoming = &job->indexManifest;
        }
        break;
    }
    return 0;
}

static int IndexEnd(SyncJob *job, const BepIndex *index)
{
    job->readIndex = false;
    if (job->indexFolder == job->count && IndexFolder(job, index)) return 1;
    Manifest *manifest = job->incoming;
    if (!manifest) return 0;
    job->incoming = NULL;
    RemoteFolder *remote = &job->remote[job->indexFolder];
    if ((remote->peerSequence != 0 || remote->receivedIndex) != (index->update != 0) ||
        index->last_sequence != job->batchSequence)
        return 1;
    if (index->update && index->prev_sequence != remote->peerSequence) {
        SD_CALL(job, manifest_discard_checkpoint)(manifest);
        return !Fail(job, "The peer index has a gap. Reconnecting.", 0);
    }
    remote->receivedIndex = true;
    uint64_t previous = remote->peerSequence;
    remote->peerSequence = index->last_sequence;
    if (index->last_sequence >= remote->info.max_sequence) {
        if (remote->peerSequence != previous &&
            !SD_CALL(job, manifest_checkpoint)(manifest, remote->peerIndexId, remote->peerSequence))
            return !Fail(job, "Could not save the SD index.", manifest->error);
        if (manifest == &job->transfer.manifest && !job->transfer.indexed) {
            job->transfer.applyEnd = manifest->end;
            job->transfer.through = job->transfer.entries;
            SetIndexed(job, true);
        } else if (remote->peerSequence != previous)
            remote->pending = true;
    }
    if (manifest == &job->indexManifest) SD_CALL(job, storage_close)(&job->indexStorage);
    return 0;
}

static int Receive(void *context, BepEvent event, const void *data, uint16_t length)
{
    SyncJob *job = context;
    FolderTransfer *transfer = &job->transfer;
    UInt16 capacity;
    UInt8 *out;
    switch (event) {
    case BEP_HELLO:
        StrCopy(job->peerName, ((const BepHello *)data)->name);
        /* Start the peer's index streams one folder at a time. Keep finished
         * folders in the config so the peer can still request their blocks. */
        return QueueCluster(job) ? 0 : 1;
    case BEP_CLUSTER_FOLDER:
        return ReceiveFolder(job, data);
    case BEP_CLUSTER:
        return ReceiveCluster(job, data);
    case BEP_INDEX_BEGIN:
        CloseServing(job);
        if (!job->configured) break;
        job->readIndex = true;
        job->indexFolder = job->count;
        job->batchSequence = 0;
        return 0;
    case BEP_FILE_BEGIN:
        if (job->indexFolder == job->count && IndexFolder(job, data)) break;
        if (job->incoming) SD_CALL(job, manifest_begin_file)(job->incoming);
        return 0;
    case BEP_BLOCK:
        if (!job->incoming || SD_CALL(job, manifest_add_block)(job->incoming, data)) return 0;
        goto index_error;
    case BEP_FILE_END: {
        if (!job->incoming) return 0;
        const BepFile *file = data;
        if (file->sequence <= job->batchSequence ||
            file->sequence <= job->remote[job->indexFolder].peerSequence) break;
        job->batchSequence = file->sequence;
        if (!SD_CALL(job, manifest_end_file)(job->incoming, file)) goto index_error;
        if (job->incoming == &transfer->manifest && !transfer->indexed) ++transfer->entries;
        return 0;
    }
    case BEP_INDEX_END:
        if (!IndexEnd(job, data)) return 0;
        if (job->error) return 1;
        break;
    case BEP_RESPONSE_BEGIN:
        if (!job->request) break;
        return 0;
    case BEP_RESPONSE_DATA: {
        if (!job->request) break;
        if (transfer->error || transfer->removed) return 0;
        if (length > transfer->block.size - transfer->blockReceived) break;
        /* A packed patch has a header and undo bytes before block zero. */
        Sha256 *blockHash = transfer->blockNumber || transfer->storage.patch ?
            &transfer->blockCopy.hash : NULL;
        StorageResult result = SD_CALL(job, storage_file_write)(&transfer->storage, data, length, blockHash);
        if (result != storageOk) FolderFail(job, SD_CALL(job, storage_error_text)(result), 0);
        else transfer->blockReceived += length;
        return 0;
    }
    case BEP_RESPONSE_END: {
        const BepResponse *response = data;
        if (!job->request || response->id != job->request) break;
        job->request = 0;
        if (transfer->error || transfer->removed) return 0;
        if (response->code != BEP_RESPONSE_OK) {
            SD_CALL(job, storage_file_abort)(&transfer->storage);
            ++transfer->skipped;
            ++transfer->changedRemote;
            NoteIssue(transfer, "Unavailable on peer:");
            transfer->downloading = false;
            CompleteEntry(job);
            return 0;
        }
        if (response->data_size != transfer->block.size ||
            transfer->blockReceived != transfer->block.size) break;
        UInt8 digest[32];
        if (transfer->blockNumber || transfer->storage.patch)
            SD_CALL(job, palm_sha256_final)(&transfer->storage.nativeHash, &transfer->blockCopy.hash, digest);
        else
            SD_CALL(job, storage_file_prefix_digest)(&transfer->storage, digest);
        if (MemCmp(digest, transfer->block.hash, sizeof(digest)) != 0) {
            if (transfer->storage.spool) SD_CALL(job, manifest_discard_checkpoint)(&transfer->manifest);
            FolderFail(job, "Block hash mismatch. File was not installed.", 0);
            return 0;
        }
        BlockComplete(transfer);
#ifdef PALMSYNCTHING_BENCHMARK
        ++transfer->blocks;
        transfer->bytes += transfer->blockReceived;
#endif
        return 0;
    }
    case BEP_REQUEST:
    {
        const BepIncomingRequest *request = data;
        /* A TLS read can contain several requests. Finish this response
         * before reusing the file handle or decoding the next one. */
        job->parser.pause = 1;
        out = TxSpace(job, &capacity);
        if (ReadVerified(job, request)) {
            job->responseSize = request->size;
            return Queue(job, BEP_CALL(job, bep_encode_response_header)(out, capacity,
                request->id, request->size)) ? 0 : 1;
        }
        return Queue(job, BEP_CALL(job, bep_encode_error)(out, capacity, request->id,
            BEP_RESPONSE_NO_FILE)) ? 0 : 1;
    }
    case BEP_PING:
        return 0;
    case BEP_CLOSE:
        Fail(job, "The Syncthing peer closed the connection.", 0);
        return 1;
    }
    return !Fail(job, "Unexpected or malformed Syncthing message.", 0);
index_error:
    return !Fail(job, "Could not write the SD index.", job->incoming->error);
}

static Boolean BufferSpace(SyncJob *job, UInt32 size)
{
    UInt32 freeBytes, largest;
    return MemHeapFreeBytes(MemPtrHeapID(job), &freeBytes, &largest) == errNone &&
        freeBytes >= size + RX_HEAP_RESERVE && largest >= size;
}

static UInt8 *AllocateHistory(void *context, UInt16 slot)
{
    return BufferSpace(context, BEP_LZ4_CHUNK) ? MemPtrNew(BEP_LZ4_CHUNK) : NULL;
}

static Boolean BeginBep(SyncJob *job)
{
#ifdef PALMSYNCTHING_BENCHMARK
    job->tlsDone = TimGetTicks();
#endif
    BEP_CALL(job, bep_parser_init)(&job->parser, job->identity->fingerprint, job->settings->peer,
        Receive, job, AllocateHistory);
    UInt32 now = TimGetSeconds();
    int64_t unixTime = now >= PALM_UNIX_EPOCH ? now - PALM_UNIX_EPOCH : 0;
    unixTime -= ((Int16)PrefGetPreference(prefTimeZone) +
        (Int16)PrefGetPreference(prefDaylightSavingAdjustment)) * 60L;
    UInt16 capacity;
    UInt8 *out = TxSpace(job, &capacity);
    int64_t timestamp = unixTime * INT64_C(1000000000) + TimGetTicks();
    if (timestamp == 0) timestamp = 1;
    const Char *name = job->settings->deviceName;
    if (!Queue(job, BEP_CALL(job, bep_encode_hello)(out, capacity, name && *name ? name : "PalmSyncthing",
        AppVersionText, timestamp)))
        return false;
    job->state = JOB_BEP;
    job->lastRx = job->lastTx = job->since = TimGetTicks();
    return true;
}

/* Keep the connection steps separate to fit the Palm code resource. */
static __attribute__((noinline)) Boolean TlsHandshake(SyncJob *job, Boolean first)
{
    PalmTlsSessionOpenResult result = { .structSize = sizeof(result) };
    Err error;
    if (first) {
        UInt32 openedAt = TimGetTicks();
        job->tlsStartDelay = openedAt - job->since;
        UInt32 options = PALM_TLS_SESSION_COOPERATIVE;
#ifdef PALMSYNCTHING_BENCHMARK
        options |= PALM_TLS_SESSION_PROFILE;
#endif
        PalmTlsPinnedSessionParams params = {
            .structSize = sizeof(params), .netRefNum = job->net,
            .socket = job->socket, .options = options,
            .timeoutTicks = job->timeout,
            .certificateP = job->identity->certificate,
            .certificateLength = job->identity->certificateLength,
            .privateKeyP = job->identity->privateKey,
            .privateKeyLength = job->identity->privateKeyLength,
            .peerFingerprintP = job->settings->peer, .alpnP = "bep/1.0"
        };
        error = PalmTlsLibSessionOpenEx(job->tls.ref, &params, &result);
        job->tlsOpenTicks = TimGetTicks() - openedAt;
        job->tlsLoadTicks = result.loadTicks;
        job->session = result.sessionId;
    } else {
        PalmTlsSessionIoParams params = {
            .structSize = sizeof(params), .sessionId = job->session,
            .timeoutTicks = job->timeout, .options = PALM_TLS_IO_COOPERATIVE
        };
        error = PalmTlsLibSessionHandshake(job->tls.ref, &params, &result);
    }
    if (error == errNone && result.status == palmTlsStatusOk) return BeginBep(job);
    if (result.netError) job->tlsNetError = result.netError;
    if (error == errNone && result.status == palmTlsStatusWouldBlock &&
        !Expired(job->since, 30)) {
        job->state = JOB_HANDSHAKE;
        return true;
    }
    job->tlsStatus = result.status;
    job->tlsElapsedTicks = TimGetTicks() - job->since;
    if (result.status == palmTlsStatusPeerMismatch)
        return Fail(job, "Peer certificate does not match its Device ID.", 0);
    if (result.status == palmTlsStatusRandomUnavailable)
        return Fail(job, RandomError(job->settings->qualifiedRandomOnly), 0);
    return Fail(job, "TLS handshake failed.", error ? (Int16)error : result.tlsError);
}

static Boolean WriteTls(SyncJob *job)
{
    PalmTlsSessionIoParams params = {
        .structSize = sizeof(params), .sessionId = job->session,
        .bufferP = job->tx + job->txAt, .length = job->txEnd - job->txAt,
        .timeoutTicks = job->timeout, .options = PALM_TLS_IO_COOPERATIVE
    };
    Boolean body = job->responseSize && job->txAt == job->txEnd;
    if (body) {
        /* The header has drained. Reuse its buffer if the parser still
         * needs the original TLS input, including on low-memory devices. */
        UInt8 *buffer = job->parser.pending ? job->tx : job->recordRx ? job->recordRx : job->rx;
        UInt16 capacity = job->parser.pending ? sizeof(job->tx) :
            job->recordRx ? RX_RECORD_SIZE : sizeof(job->rx);
        if (job->responseAt == job->responseEnd) {
            UInt32 length = job->responseSize > capacity ? capacity : job->responseSize;
            UInt32 received = 0;
            Err error = VFSFileRead(job->responseFile, length, buffer, &received);
            if ((error != errNone && error != vfsErrFileEOF) || received != length)
                return Fail(job, "SD read failed while sending a block.", error);
            job->responseAt = 0;
            job->responseEnd = (UInt16)length;
        }
        params.bufferP = buffer + job->responseAt;
        params.length = job->responseEnd - job->responseAt;
    }
    PalmTlsSessionIoResult result = { .structSize = sizeof(result) };
    Err error = PalmTlsLibSessionWrite(job->tls.ref, &params, &result);
    if (error != errNone || (result.status != palmTlsStatusOk &&
                            result.status != palmTlsStatusWouldBlock)) {
        job->tlsStatus = result.status;
        return Fail(job, "TLS write failed.", error ? (Int16)error : result.tlsError);
    }
    if (result.transferred > params.length) return Fail(job, "Invalid TLS write count.", 0);
    if (result.transferred) {
        if (body) {
            job->responseAt += (UInt16)result.transferred;
            job->responseSize -= result.transferred;
            if (!job->responseSize) {
                VFSFileClose(job->responseFile);
                job->responseFile = vfsInvalidFileRef;
                job->lastServed = job->lastTx ? job->lastTx : 1;
                job->responseAt = job->responseEnd = 0;
            }
        } else {
            job->txAt += (UInt16)result.transferred;
        }
        job->lastTx = TimGetTicks();
        if (job->txAt == job->txEnd && !job->responseSize) job->txAt = job->txEnd = 0;
    } else if (Expired(job->lastTx, 35)) {
        return Fail(job, "Timed out writing to the peer.", 0);
    } else {
        job->waitingForTls = true;
    }
    return true;
}

/* The download reader and SD file checks run in separate event-loop slices. */
static void EnsureRecordBuffer(SyncJob *job)
{
    if (!job->triedRecordRx) {
        job->triedRecordRx = true;
        /* Allocate after the handshake and index, when PalmTLS already has
         * its receive buffer. Keep room for VFS and UI allocations. */
        if (BufferSpace(job, RX_RECORD_SIZE))
            job->recordRx = MemPtrNew(RX_RECORD_SIZE);
    }
}

static Boolean FeedBep(SyncJob *job, const UInt8 *buffer, UInt16 length)
{
    BepStatus status = BEP_CALL(job, bep_parser_feed)(&job->parser, buffer, length);
    if (status == BEP_OK) return true;
    if (job->error) return false;
    if (status == BEP_COMPRESSED)
        return Fail(job, "Peer uses unsupported compression.", 0);
    if (status == BEP_NO_MEMORY)
        return Fail(job, "Low memory. Set peer compression to Never.", 0);
    return Fail(job, "Malformed Syncthing message.", status);
}

static Boolean ReadTls(SyncJob *job)
{
    if (job->request) EnsureRecordBuffer(job);
    UInt8 *buffer = job->request && job->recordRx ? job->recordRx : job->rx;
    UInt16 capacity = buffer == job->recordRx ? RX_RECORD_SIZE : sizeof(job->rx);
    PalmTlsSessionIoParams params = {
        .structSize = sizeof(params), .sessionId = job->session,
        .bufferP = buffer, .length = capacity, .timeoutTicks = job->timeout,
        .options = PALM_TLS_IO_COOPERATIVE
    };
    PalmTlsSessionIoResult result = { .structSize = sizeof(result) };
#ifdef PALMSYNCTHING_BENCHMARK
    UInt32 started = job->request ? TimGetTicks() : 0;
#endif
    Err error = PalmTlsLibSessionRead(job->tls.ref, &params, &result);
#ifdef PALMSYNCTHING_BENCHMARK
    if (job->request) {
        job->transfer.downloadReadTicks += TimGetTicks() - started;
        ++job->transfer.downloadReadCalls;
    }
#endif
    if (error == errNone && result.status == palmTlsStatusWouldBlock) {
        job->waitingForTls = true;
        return true;
    }
    if (error != errNone || result.status != palmTlsStatusOk) {
        job->tlsStatus = result.status;
        return Fail(job, "TLS read failed.", error ? (Int16)error : result.tlsError);
    }
    if (!result.transferred)
        return Fail(job, job->presence ? "Peer disconnected." :
            "Peer disconnected before sync completed.", 0);
    if (result.transferred > capacity) return Fail(job, "Invalid TLS read count.", 0);
    job->lastRx = TimGetTicks();
    return FeedBep(job, buffer, (UInt16)result.transferred);
}

static Boolean FilePrepared(SyncJob *job, StorageResult result)
{
    FolderTransfer *transfer = &job->transfer;
    transfer->preparing = result == storageChecking;
    if (transfer->preparing) return true;
    if (result == storageOk) {
        transfer->downloading = true;
        transfer->blockNumber = 0;
        if (transfer->storage.previous) {
            EnsureRecordBuffer(job);
            if (!transfer->storage.patch) {
                SD_CALL(job, manifest_previous_blocks)(&transfer->manifest, &transfer->entry,
                    &transfer->storage, &transfer->previousBlocks);
                result = SD_CALL(job, manifest_plan_patch)(&transfer->manifest, &transfer->entry,
                    &transfer->previousBlocks, &transfer->storage);
                if (result != storageOk) {
                    transfer->downloading = false;
                    if (result != storageChecking)
                        return FolderFail(job, SD_CALL(job, storage_error_text)(result), 0);
                    transfer->preparing = true;
                    return true;
                }
            }
            SD_CALL(job, sha256_init)(&transfer->blockList);
            /* Start the first candidate read on the next event-loop slice. */
            transfer->block.offset = 0;
            transfer->blockReceived = 0;
            return true;
        }
        return NextBlock(job);
    }
    if (result == storageUnchanged) {
        ++transfer->unchanged;
        if (!RememberInstalled(job) || transfer->error) return true;
        if (!Advertise(job)) return false;
    }
    else if (result == storageConflict) {
        ++transfer->conflicts;
        NoteIssue(transfer, "Local conflict:");
    }
    else if (result == storageUnsafePath) {
        ++transfer->skipped;
        ++transfer->unsafePaths;
        NoteIssue(transfer, "Unsupported SD path:");
    }
    else return FolderFail(job, SD_CALL(job, storage_error_text)(result), 0);
    CompleteEntry(job);
    return true;
}

static Boolean NextFile(SyncJob *job)
{
    FolderTransfer *transfer = &job->transfer;
    LocalScan *scan = &transfer->local;
    ManifestResult next = transfer->manifest.next >= transfer->applyEnd ?
        manifestDone : SD_CALL(job, manifest_next)(&transfer->manifest, &transfer->entry);
    switch (next) {
    case manifestDone:
        transfer->done = true;
        return true;
    case manifestIo:
        return FolderFail(job, "Could not read SD index.", 0);
    case manifestSkip:
        /* A second revision may arrive while fetching an earlier file.
         * The new revision lies beyond this pass's applyEnd. */
        if (scan->scanOffsets && transfer->manifest.end > transfer->applyEnd &&
            *ScannedSlot(scan->scanOffsets, transfer->manifest.current) ==
                (transfer->manifest.current | SCANNED_DEFERRED)) {
            ++transfer->skipped;
            ++transfer->changedRemote;
            NoteIssue(transfer, "Peer changed during sync:");
        }
        CompleteEntry(job);
        return true;
    case manifestCollision:
        ++transfer->conflicts;
        ++transfer->caseCollisions;
        NoteIssue(transfer, "Case collision:");
        CompleteEntry(job);
        return true;
    case manifestFile:
        break;
    }

    const BepFile *file = &transfer->entry.file;
    UInt32 offset = transfer->manifest.current;
    UInt32 mark = scan->scanOffsets ? *ScannedSlot(scan->scanOffsets, offset) : 0;
    /* A local conflict for this exact peer entry was already reported. */
    if (mark == (offset | SCANNED_SKIP)) { CompleteEntry(job); return true; }
    /* The scan compared the exact version vector too. Avoid looking up
     * the same local record again until an append invalidates the hint. */
    Boolean installed = mark == (offset | SCANNED_INSTALLED);
    Boolean scanned = installed || mark == offset;
    transfer->alreadyInstalled = installed && scan->manifest.end == scan->initialLocalEnd;
    Boolean tracked = false;
    Boolean alreadyDeleted = false;
    /* The scan already compared this peer entry with the original Palm index. */
    if (job->folders[job->active].direction == SYNC_SEND_RECEIVE &&
        !(scanned && scan->manifest.end == scan->initialLocalEnd) &&
        file->name_valid && SD_CALL(job, storage_path_valid)(file->name)) {
        ManifestEntry local;
        if (!SD_CALL(job, manifest_find_checked)(&scan->manifest, file->name, &local, &tracked))
            return FolderFail(job, "Could not read the Palm file index.", 0);
        if (tracked) {
            alreadyDeleted = local.file.deleted;
            BepVersionOrder order = BEP_CALL(job, bep_version_compare)(&local.file, file);
            if (order == BEP_VERSION_NEWER) { CompleteEntry(job); return true; }
            if (order == BEP_VERSION_CONCURRENT || order == BEP_VERSION_INVALID) {
                ++transfer->conflicts;
                NoteIssue(transfer, "Both copies changed:");
                CompleteEntry(job);
                return true;
            }
        }
    }
    if (file->deleted) {
        if (tracked && transfer->entry.usable &&
            !file->invalid && !file->encrypted && file->type == BEP_REGULAR) {
            /* A repeated tombstone must not remove a file recreated between
             * local scans, even when it has the original bytes. */
            StorageResult result = alreadyDeleted ? storageOk :
                SD_CALL(job, storage_delete_received)(&transfer->storage, file->name);
            if (result == storageConflict) {
                ++transfer->conflicts;
                NoteIssue(transfer, "Remote delete conflicts with:");
            } else if (result != storageOk) {
                return FolderFail(job, SD_CALL(job, storage_error_text)(result), 0);
            } else {
                if (!RememberInstalled(job) || transfer->error) return true;
                if (!Advertise(job)) return false;
            }
        }
        CompleteEntry(job);
        return true;
    }
    if (!transfer->entry.usable || file->encrypted ||
        file->invalid || (file->type != BEP_REGULAR && file->type != BEP_DIRECTORY)) {
        const Char *pathError = SD_CALL(job, storage_path_error)(file->name_valid ? file->name : NULL);
        ++transfer->skipped;
        NoteIssue(transfer, pathError ? pathError : "Skipped:");
        if (pathError) ++transfer->unsafePaths;
        else if (file->invalid || file->encrypted) ++transfer->invalidFiles;
        else if (file->type >= 2 && file->type <= 4) ++transfer->symlinks;
        else if (file->size > 0x7fffffffUL) ++transfer->tooLarge;
        else ++transfer->invalidFiles;
        CompleteEntry(job);
        return true;
    }
    if (file->type == BEP_REGULAR) {
#ifdef PALMSYNCTHING_BENCHMARK
        UInt32 started = TimGetTicks();
#endif
        /* A deferred file has no peer scan mark. Every replacement still
         * hashes the entire original under an exclusive handle. */
        StorageResult result = scanned &&
            SD_CALL(job, storage_scanned_unchanged)(&transfer->storage, file->name, (UInt32)file->size) ?
            storageUnchanged : SD_CALL(job, storage_file_begin)(&transfer->storage, file->name,
                (UInt32)file->size, transfer->entry.version, alreadyDeleted,
                transfer->entry.blocks == 1 ? (UInt32)file->size : file->block_size);
#ifdef PALMSYNCTHING_BENCHMARK
        transfer->fileBeginTicks += TimGetTicks() - started;
#endif
        return FilePrepared(job, result);
    }

    StorageResult result = SD_CALL(job, storage_make_directory)(&transfer->storage, file->name);
    if (result == storageOk || result == storageUnchanged) {
        CompleteEntry(job);
        return Advertise(job);
    }
    if (result == storageConflict) {
        ++transfer->conflicts;
        NoteIssue(transfer, "Directory conflict:");
    }
    else if (result == storageUnsafePath) {
        ++transfer->skipped;
        ++transfer->unsafePaths;
        NoteIssue(transfer, "Unsupported SD path:");
    }
    else return FolderFail(job, SD_CALL(job, storage_error_text)(result), 0);
    CompleteEntry(job);
    return true;
}

static ManifestLinks *LocalLinks(ManifestLinks *peer)
{
    return peer ? (ManifestLinks *)((UInt8 *)peer + MANIFEST_LINK_BYTES(peer->bits)) : NULL;
}

static void AllocateManifestLinks(SyncJob *job, UInt32 reserve, Boolean large)
{
    for (UInt16 bits = large ? MANIFEST_MAX_BITS : MANIFEST_CACHE_BITS;
         bits >= MANIFEST_CACHE_BITS; --bits) {
        UInt32 size = 2UL * MANIFEST_LINK_BYTES(bits);
        UInt32 extra = bits > MANIFEST_CACHE_BITS ? STORAGE_SCAN_CACHE_SIZE : 0;
        if (!BufferSpace(job, size + reserve + extra)) continue;
        ManifestLinks *links = MemPtrNew(size);
        if (!links) continue;
        MemSet(links, size, 0);
        links->bits = bits;
        LocalLinks(links)->bits = bits;
        job->manifestLinks = links;
        return;
    }
}

static ScanOffsets *AllocateScanOffsets(SyncJob *job, UInt32 entries)
{
    /* Grow at three-quarters occupancy, up to 4,096 offsets per side. */
    UInt16 bits = SCANNED_BITS;
    while (bits < SCANNED_MAX_BITS && entries > (3UL << (bits - 2))) ++bits;
    for (; bits >= SCANNED_BITS; --bits) {
        UInt32 size = SCANNED_BYTES(bits);
        UInt32 extra = bits > SCANNED_BITS ? STORAGE_SCAN_CACHE_SIZE + BEP_LZ4_CHUNKS * BEP_LZ4_CHUNK : 0;
        if (!BufferSpace(job, size + extra)) continue;
        ScanOffsets *offsets = MemPtrNew(size);
        if (!offsets) continue;
        MemSet(offsets, size, 0);
        offsets->bits = bits;
        return offsets;
    }
    return NULL;
}

/* Only the first open on a connection can renumber offsets. Later
 * callbacks and incremental passes rely on the saved cursor and advert IDs. */
static Boolean CompactAtOpen(SyncJob *job, Boolean local, uint64_t indexId,
                             uint64_t sequence, UInt32 *entries)
{
    FolderTransfer *transfer = &job->transfer;
    PalmStorage *store = &transfer->storage;
    Manifest *source = local ? &transfer->local.manifest : &transfer->manifest;
    if (!transfer->firstPass || !manifest_should_compact(source, *entries) ||
        !BufferSpace(job, 32UL * 1024)) return true;
    FileRef target = SD_CALL(job, storage_compact_begin)(store);
    if (!target) return true;
    UInt8 digest[32];
    Boolean built = manifest_compact(&job->code, source, target, indexId, sequence, *entries,
                                     &store->nativeHash, digest);
    FileRef *file = local ? &transfer->local.file : &store->spool;
    if (built) {
        Err error = VFSFileClose(*file);
        *file = vfsInvalidFileRef;
        if (error) {
            SD_CALL(job, storage_compact_index)(store, target, local, NULL);
            return false;
        }
    }
    if (SD_CALL(job, storage_compact_index)(store, target, local, built ? digest : NULL) != storageOk)
        return false;
    if (!built) return true;
    FileRef reopened;
    StorageResult status = local ? SD_CALL(job, storage_local_index)(store, &reopened) :
        SD_CALL(job, storage_spool_open)(store, &reopened);
    if (status != storageOk) return false;
    *file = reopened;
    ManifestLinks *links = source->links;
    if (links) MemSet(links->slots, (1UL << links->bits) * sizeof(ManifestLink), 0);
    uint64_t saved;
    return SD_CALL(job, manifest_open)(source, reopened, indexId, sequence, &saved, entries, links) &&
        saved == sequence;
}

static Boolean StartLocal(SyncJob *job)
{
    FolderTransfer *transfer = &job->transfer;
    LocalScan *scan = &transfer->local;
    UInt32 entries;
    StorageResult result = SD_CALL(job, storage_local_index)(&transfer->storage, &scan->file);
    if (result != storageOk) return FolderFail(job, SD_CALL(job, storage_error_text)(result), 0);
    if (job->scanLocal) {
        EnsureRecordBuffer(job);
        scan->scanOffsets = AllocateScanOffsets(job, transfer->entries);
        if (!job->manifestLinks) {
            AllocateManifestLinks(job, 0, transfer->entries > 768);
            transfer->manifest.links = job->manifestLinks;
        }
    }
    ManifestLinks *links = LocalLinks(job->manifestLinks);
    if (!SD_CALL(job, manifest_open)(&scan->manifest, scan->file, LOCAL_INDEX_ID, INT64_MAX,
        &scan->sequence, &entries, links))
        return FolderFail(job, "Could not open the Palm file index.", 0);
    if (!CompactAtOpen(job, true, LOCAL_INDEX_ID, scan->sequence, &entries))
        return FolderFail(job, "Could not compact the Palm index.", 0);
    scan->localEntries = entries;
    scan->initialLocalEnd = scan->manifest.end;
    scan->initialPeerEnd = transfer->manifest.end;
    if (!job->scanLocal) return true;
    if (transfer->entries + entries >= 64 && BufferSpace(job, STORAGE_SCAN_CACHE_SIZE))
        SD_CALL(job, storage_cache_catalog)(&transfer->storage, true);
    result = SD_CALL(job, storage_open_directory)(&transfer->storage, "", &scan->directories[0]);
    if (result != storageOk) return FolderFail(job, SD_CALL(job, storage_error_text)(result), 0);
    scan->depth = 1;
    scan->iterators[0] = vfsIteratorStart;
    return true;
}

static int64_t PalmUnixTime(void)
{
    int64_t seconds = TimGetSeconds();
    seconds -= PALM_UNIX_EPOCH;
    seconds -= ((Int16)PrefGetPreference(prefTimeZone) +
                (Int16)PrefGetPreference(prefDaylightSavingAdjustment)) * 60L;
    return seconds > 0 ? seconds : 1;
}

static Boolean LocalConflict(FolderTransfer *transfer, const BepFile *file, const Char *reason)
{
    UInt32 offset = transfer->manifest.current;
    MarkPeerScan(transfer->local.scanOffsets, offset, SCANNED_SKIP);
    transfer->entry.file = *file;
    ++transfer->conflicts;
    NoteIssue(transfer, reason);
    return true;
}

/* Remember the exact entries compared during this scan. A new peer update
 * has a different offset. Only a matching whole-file digest can turn the
 * candidate offset into an unchanged mark. */
static Boolean ScanIndexes(SyncJob *job, ManifestEntry *local, Boolean *hasLocal,
                           ManifestEntry *remote, Boolean *hasRemote)
{
    FolderTransfer *transfer = &job->transfer;
    LocalScan *scan = &transfer->local;
#ifdef PALMSYNCTHING_BENCHMARK
    UInt32 indexStarted = TimGetTicks();
#endif
    if (!SD_CALL(job, manifest_find_checked)(&scan->manifest, scan->path, local, hasLocal) ||
        !SD_CALL(job, manifest_find_checked)(&transfer->manifest, scan->path, remote, hasRemote))
        return false;
#ifdef PALMSYNCTHING_BENCHMARK
    transfer->scanIndexTicks += TimGetTicks() - indexStarted;
#endif
    /* A recreated path descends from its tombstone, even if the old catalog
     * digest happens to match the new file. */
    if (*hasLocal && local->file.deleted) scan->hasBaseline = false;
    scan->matchingPeer = 0;
    if (!scan->scanOffsets) return true;
    BepVersionOrder order = BEP_VERSION_EQUAL;
    if (*hasLocal) {
        UInt32 key = scan->manifest.current | SCANNED_LOCAL_KEY;
        if (*hasRemote) order = BEP_CALL(job, bep_version_compare)(&local->file, &remote->file);
        UInt32 *slot = ScannedSlot(scan->scanOffsets, key);
        if (!*slot) ++scan->occupiedSlots;
        *slot = *hasRemote && order != BEP_VERSION_NEWER ?
            key | SCANNED_SKIP : key;
    }
    scan->matchingLocal = *hasLocal && order == BEP_VERSION_EQUAL;
    if (scan->hasBaseline && *hasRemote && remote->usable &&
        remote->file.type == BEP_REGULAR && !remote->file.deleted && !remote->file.invalid &&
        !remote->file.encrypted && remote->file.size == scan->size &&
        (order == BEP_VERSION_EQUAL || order == BEP_VERSION_OLDER) &&
        MemCmp(remote->version, scan->baselineVersion, 32) == 0)
        scan->matchingPeer = transfer->manifest.current;
    return true;
}

static Boolean FinishLocalFile(SyncJob *job, Boolean singleBlock, const UInt8 digest[32])
{
    FolderTransfer *transfer = &job->transfer;
    LocalScan *scan = &transfer->local;
    ManifestEntry local, remote;
    Boolean hasLocal, hasRemote;
    UInt8 blockVersion[32];
    const SyncFolder *folder = &job->folders[job->active];
    Err error = VFSFileClose(scan->input);
    scan->input = vfsInvalidFileRef;
    if (error != errNone) return FolderFail(job, "Could not close the Palm file.", error);
    /* A digest-only match already has the comparison from BeginLocalHash.
     * Re-read the indexes for an edit before publishing a new version. */
    if (scan->hashMode != scanCheck && !ScanIndexes(job, &local, &hasLocal, &remote, &hasRemote))
        return FolderFail(job, "Could not compare the Palm and peer indexes.", 0);
    if (scan->hashMode == scanCheck ||
        (scan->hasBaseline && MemCmp(digest, scan->baselineDigest, 32) == 0)) {
        if (scan->matchingPeer)
            MarkPeerScan(scan->scanOffsets, scan->matchingPeer,
                         scan->matchingLocal ? SCANNED_INSTALLED : 0);
        return true;
    }
    Boolean recreated = hasLocal && local.file.deleted;
    Boolean hasBaseline = scan->hasBaseline;
    Sha256 blocks;
    if (singleBlock) {
        SD_CALL(job, sha256_init)(&blocks);
        SD_CALL(job, sha256_update)(&blocks, digest, STORAGE_DIGEST_SIZE);
    } else {
        blocks = scan->manifest.version;
    }
    SD_CALL(job, palm_sha256_final)(&transfer->storage.nativeHash, &blocks, blockVersion);
    BepFile next = {0};
    if (hasLocal && !local.file.invalid && !local.file.deleted &&
        MemCmp(local.version, blockVersion, 32) == 0)
        return true;
    if (hasRemote && remote.file.deleted && !recreated)
        return true; /* A kept copy from the receive-only era. */
    if (hasRemote && (remote.file.type != BEP_REGULAR || !remote.usable || remote.file.invalid))
        return true;
    if (!hasLocal && hasRemote && !hasBaseline) {
        if (MemCmp(remote.version, blockVersion, 32) == 0) return true;
        return LocalConflict(transfer, &remote.file, "Different untracked copies:");
    }
    if (hasRemote && hasBaseline && MemCmp(remote.version, scan->baselineVersion, 32) == 0) {
        next = remote.file;
    } else if (hasLocal) {
        next = local.file;
    } else if (hasRemote) {
        return LocalConflict(transfer, &remote.file, "Both copies changed:");
    }
    next.type = BEP_REGULAR;
    next.deleted = next.invalid = next.encrypted = 0;
    next.size = scan->size;
    next.block_size = BEP_BLOCK_MIN;
    next.modified_s = PalmUnixTime();
    next.modified_ns = 0;
    next.sequence = scan->sequence + 1;
    next.name_valid = 1;
    StrCopy(next.name, scan->path);
    if (!BEP_CALL(job, bep_version_advance)(&next, job->identity->fingerprint, next.modified_s))
        return FolderFail(job, "Could not advance the Palm file version.", 0);
    if (hasRemote && BEP_CALL(job, bep_version_compare)(&next, &remote.file) != BEP_VERSION_NEWER)
        return LocalConflict(transfer, &next, "Both copies changed:");
    if (folder->direction == SYNC_PREVIEW) {
        ++transfer->uploads;
        transfer->entry.file = next;
        NoteIssue(transfer, "Would send:");
        return true;
    }
    /* A single block is the whole-file digest. Stage it only when publishing. */
    if (singleBlock) {
        BepBlock block = {.size = scan->size, .hash_valid = 1};
        MemMove(block.hash, digest, sizeof(block.hash));
        SD_CALL(job, manifest_begin_file)(&scan->manifest);
        if (!SD_CALL(job, manifest_add_block)(&scan->manifest, &block))
            return FolderFail(job, "Could not stage Palm file blocks.", 0);
    }
    if (!SD_CALL(job, manifest_end_file)(&scan->manifest, &next) ||
        !SD_CALL(job, manifest_checkpoint)(&scan->manifest, LOCAL_INDEX_ID, next.sequence))
        return FolderFail(job, "Could not save the Palm file index.", 0);
    scan->sequence = next.sequence;
    StorageResult result = SD_CALL(job, storage_track_local)(&transfer->storage, scan->path,
        blockVersion, digest);
    if (result != storageOk) return FolderFail(job, SD_CALL(job, storage_error_text)(result), 0);
    return true;
}

static Boolean BeginLocalHash(SyncJob *job)
{
    FolderTransfer *transfer = &job->transfer;
    LocalScan *scan = &transfer->local;
    StorageResult result = SD_CALL(job, storage_local_baseline)(&transfer->storage, scan->path,
        scan->baselineVersion, scan->baselineDigest, &scan->hasBaseline);
    if (result != storageOk) return FolderFail(job, SD_CALL(job, storage_error_text)(result), 0);
    scan->offset = scan->hashed = 0;
    scan->hashMode = scanFull;
    SD_CALL(job, sha256_init)(&scan->content);
    if (scan->size <= BEP_BLOCK_MIN) return true;

    ManifestEntry local, remote;
    Boolean hasLocal = false, hasRemote = false;
    if (scan->hasBaseline && !ScanIndexes(job, &local, &hasLocal, &remote, &hasRemote))
        return FolderFail(job, "Could not compare the Palm and peer indexes.", 0);
    if (!scan->hasBaseline || !hasLocal || local.file.type != BEP_REGULAR ||
        local.file.size != scan->size) {
        /* A new, recreated, or resized file probably needs an upload. */
        SD_CALL(job, manifest_begin_file)(&scan->manifest);
        return true;
    }

    /* A private installed entry cannot be replayed as an upload. Defer its
     * check only when this pass will apply a newer revision and any local
     * edit would conflict. NextFile still verifies the entire original. */
    scan->hashMode = scanCheck;
    Manifest *peer = &transfer->manifest;
    if (!local.file.invalid || job->keepOpen ||
        job->folders[job->active].direction != SYNC_SEND_RECEIVE ||
        !hasRemote || peer->current < peer->next || peer->current >= transfer->applyEnd ||
        !remote.usable || remote.file.deleted || remote.file.invalid ||
        remote.file.encrypted || remote.file.type != BEP_REGULAR ||
        MemCmp(remote.version, scan->baselineVersion, 32) == 0 ||
        !BEP_CALL(job, bep_version_edit_conflicts)(&local.file, &remote.file, job->identity->fingerprint) ||
        !MarkPeerScan(scan->scanOffsets, peer->current, SCANNED_DEFERRED))
        return true;

    Err error = VFSFileClose(scan->input);
    scan->input = vfsInvalidFileRef;
    if (error != errNone) return FolderFail(job, "Could not close the Palm file.", error);
    ++scan->scannedFiles;
#ifdef PALMSYNCTHING_BENCHMARK
    transfer->deferredBytes += scan->size;
#endif
    return true;
}

static Boolean ScanLocal(SyncJob *job)
{
    FolderTransfer *transfer = &job->transfer;
    LocalScan *scan = &transfer->local;
    PalmStorage *storage = &transfer->storage;
    if (scan->input) {
        Boolean singleBlock = scan->size <= BEP_BLOCK_MIN;
        Boolean digestReady = false;
        UInt8 *digest = scan->digest;
        EnsureRecordBuffer(job);
        UInt8 *buffer = job->recordRx ? job->recordRx : job->rx;
        UInt16 capacity = job->recordRx ? RX_RECORD_SIZE : sizeof(job->rx);
        UInt32 size = scan->size - scan->offset;
        if (size > capacity) size = capacity;
        if (size) {
            UInt32 read;
#ifdef PALMSYNCTHING_BENCHMARK
            UInt32 started = TimGetTicks();
#endif
            Err error = VFSFileRead(scan->input, size, buffer, &read);
            if ((error != errNone && error != vfsErrFileEOF) || read != size)
                return FolderFail(job, "Could not read a Palm file.", error);
#ifdef PALMSYNCTHING_BENCHMARK
            UInt32 readDone = TimGetTicks();
            transfer->scanReadTicks += readDone - started;
            ++transfer->scanReads;
            transfer->scanBytes += size;
#endif
            digestReady = singleBlock && size == scan->size;
            if (digestReady)
                SD_CALL(job, palm_sha256_digest)(&storage->nativeHash, buffer, size, digest);
            else if (scan->hashMode == scanBlocks)
                SD_CALL(job, palm_sha256_update)(&storage->nativeHash, &scan->hash, buffer, size);
            else if (scan->hashMode == scanCheck || scan->offset < BEP_BLOCK_MIN)
                SD_CALL(job, palm_sha256_update)(&storage->nativeHash, &scan->content, buffer, size);
            else
                SD_CALL(job, palm_sha256_update_pair)(&storage->nativeHash, &scan->hash,
                    &scan->content, buffer, size);
#ifdef PALMSYNCTHING_BENCHMARK
            transfer->scanHashTicks += TimGetTicks() - readDone;
            if (scan->hashMode != scanCheck && scan->offset >= BEP_BLOCK_MIN)
                transfer->scanBlockBytes += size;
#endif
            scan->offset += size;
            scan->hashed += size;
        }
        if (scan->hashMode == scanCheck) {
            /* Preserve block zero for a possible upload. Only locally changed
             * files need to read the rest again to construct the block list. */
            if (scan->offset == BEP_BLOCK_MIN) scan->hash = scan->content;
            if (scan->offset < scan->size) return true;
#ifdef PALMSYNCTHING_BENCHMARK
            UInt32 hashStarted = TimGetTicks();
#endif
            SD_CALL(job, palm_sha256_final)(&transfer->storage.nativeHash, &scan->content, digest);
#ifdef PALMSYNCTHING_BENCHMARK
            transfer->scanHashTicks += TimGetTicks() - hashStarted;
#endif
            digestReady = true;
            if (MemCmp(digest, scan->baselineDigest, 32) != 0) {
                Err error = VFSFileSeek(scan->input, vfsOriginBeginning, BEP_BLOCK_MIN);
                if (error != errNone) return FolderFail(job, "Could not reread the Palm file.", error);
                scan->hashMode = scanBlocks;
                scan->offset = scan->hashed = BEP_BLOCK_MIN;
                SD_CALL(job, manifest_begin_file)(&scan->manifest);
            }
        }
        if (!singleBlock && scan->hashMode != scanCheck &&
            (scan->hashed == BEP_BLOCK_MIN || scan->offset == scan->size)) {
            BepBlock block = {.offset = scan->offset - scan->hashed,
                              .size = scan->hashed, .hash_valid = 1};
#ifdef PALMSYNCTHING_BENCHMARK
            UInt32 started = TimGetTicks();
#endif
            /* The whole-file and block digests share the first 128 KiB. */
            if (!block.offset && scan->hashMode == scanFull) scan->hash = scan->content;
            SD_CALL(job, palm_sha256_final)(&transfer->storage.nativeHash, &scan->hash, block.hash);
            if (!SD_CALL(job, manifest_add_block)(&scan->manifest, &block))
                return FolderFail(job, "Could not stage Palm file blocks.", 0);
            scan->hashed = 0;
            SD_CALL(job, sha256_init)(&scan->hash);
#ifdef PALMSYNCTHING_BENCHMARK
            transfer->scanStageTicks += TimGetTicks() - started;
#endif
        }
        if (scan->offset == scan->size) {
            UInt32 end = singleBlock || scan->hashMode == scanCheck ?
                scan->manifest.end : scan->manifest.begin;
            uint64_t sequence = scan->sequence;
            if (!digestReady && scan->hashMode != scanBlocks) {
#ifdef PALMSYNCTHING_BENCHMARK
                UInt32 started = TimGetTicks();
#endif
                SD_CALL(job, palm_sha256_final)(&transfer->storage.nativeHash, &scan->content, digest);
#ifdef PALMSYNCTHING_BENCHMARK
                transfer->scanHashTicks += TimGetTicks() - started;
#endif
            }
#ifdef PALMSYNCTHING_BENCHMARK
            UInt32 started = TimGetTicks();
#endif
            Boolean result = FinishLocalFile(job, singleBlock, digest);
            ++scan->scannedFiles;
#ifdef PALMSYNCTHING_BENCHMARK
            transfer->scanCompareTicks += TimGetTicks() - started;
#endif
            if (scan->sequence == sequence) scan->manifest.end = end;
            return result;
        }
        return true;
    }
    if (!scan->depth) {
        if (transfer->firstPass) {
            StorageResult result = SD_CALL(job, storage_compact_catalog)(storage);
            if (result == storageChecking) return true;
            if (result != storageOk)
                return FolderFail(job, SD_CALL(job, storage_error_text)(result), 0);
        }
        /* Keep the optional bucket cache through the peer pass. Successful
         * appends update it and storage_close releases it with the folder. */
        /* Count occupied slots, not lookups. Collisions and history only
         * lower the count. Skip the deletion walk only if every record in
         * the unchanged local index was found by exact name on this card. */
        if (scan->occupiedSlots == scan->localEntries && scan->manifest.end == scan->initialLocalEnd)
            scan->deletionsChecked = true;
        scan->done = true;
        return true;
    }
    UInt16 parent = scan->depth - 1;
    if (scan->iterators[parent] == vfsIteratorStop) {
        if (VFSFileClose(scan->directories[--scan->depth]) != errNone)
            return FolderFail(job, "Could not close the Palm directory.", 0);
        return true;
    }
    Char name[256];
    FileInfoType info = {.nameP = name, .nameBufLen = sizeof(name)};
    Err error = VFSDirEntryEnumerate(scan->directories[parent], &scan->iterators[parent], &info);
    if (error == expErrEnumerationEmpty) { scan->iterators[parent] = vfsIteratorStop; return true; }
    if (error != errNone) return FolderFail(job, "Could not scan the Palm directory.", error);
    UInt16 base = scan->lengths[parent];
    if (base) scan->path[base++] = '/';
    if (base + StrLen(name) > STORAGE_PATH_MAX) return true;
    StrCopy(scan->path + base, name);
    if ((name[0] == '.' && name[1] == '_') || !SD_CALL(job, storage_path_valid)(scan->path) ||
            (info.attributes & (vfsFileAttrLink | vfsFileAttrVolumeLabel |
            vfsFileAttrHidden | vfsFileAttrSystem)))
        return true;
    if (info.attributes & vfsFileAttrDirectory) {
        if (scan->depth == LOCAL_SCAN_DEPTH) return FolderFail(job, "Palm path is too deep.", 0);
        StorageResult result = SD_CALL(job, storage_open_directory)(storage, scan->path,
            &scan->directories[scan->depth]);
        if (result != storageOk) return FolderFail(job, SD_CALL(job, storage_error_text)(result), 0);
        scan->iterators[scan->depth] = vfsIteratorStart;
        scan->lengths[scan->depth++] = StrLen(scan->path);
        return true;
    }
    StorageResult result = SD_CALL(job, storage_open_local)(storage, scan->path, &scan->input);
    if (result != storageOk) return FolderFail(job, SD_CALL(job, storage_error_text)(result), 0);
    if (VFSFileSize(scan->input, &scan->size) != errNone)
        return FolderFail(job, "Could not index the Palm file.", 0);
    if (scan->size > INT32_MAX) {
        VFSFileClose(scan->input);
        scan->input = vfsInvalidFileRef;
        StrCopy(transfer->entry.file.name, scan->path);
        transfer->entry.file.name_valid = 1;
        ++transfer->skipped;
        ++transfer->tooLarge;
        NoteIssue(transfer, "Palm file exceeds SD seek limit:");
        return true;
    }
#ifdef PALMSYNCTHING_BENCHMARK
    UInt32 started = TimGetTicks();
    Boolean ready = BeginLocalHash(job);
    transfer->scanCompareTicks += TimGetTicks() - started;
    return ready;
#else
    return BeginLocalHash(job);
#endif
}

#ifdef PALMSYNCTHING_BENCHMARK
static Boolean ProfileStep(SyncJob *job, Boolean (*step)(SyncJob *), UInt32 *ticks)
{
    UInt32 started = TimGetTicks();
    Boolean result = step(job);
    *ticks += TimGetTicks() - started;
    return result;
}
#define PROFILE_STEP(job, fn, field) ProfileStep(job, fn, &job->transfer.field)
#else
#define PROFILE_STEP(job, fn, field) fn(job)
#endif

static Boolean ReplayLocal(SyncJob *job)
{
    FolderTransfer *transfer = &job->transfer;
    LocalScan *scan = &transfer->local;
    if (!scan->manifest.replayable) { scan->replay = true; return true; }
    ManifestEntry peer;
    switch (SD_CALL(job, manifest_next)(&scan->manifest, &transfer->entry)) {
    case manifestDone: scan->replay = true; return true;
    case manifestSkip: return true;
    case manifestIo: return FolderFail(job, "Could not read the Palm file index.", 0);
    case manifestCollision: return FolderFail(job, "Palm path has a case collision.", 0);
    case manifestFile: break;
    }
    if (transfer->entry.file.invalid || transfer->entry.advertised == job->indexId)
        return true;
    /* A peer update invalidates the comparison from the directory scan. */
    UInt32 key = scan->manifest.current | SCANNED_LOCAL_KEY;
    if (scan->scanOffsets && transfer->manifest.end == scan->initialPeerEnd &&
        *ScannedSlot(scan->scanOffsets, key) == (key | SCANNED_SKIP))
        return true;
    Boolean found;
    if (!SD_CALL(job, manifest_find_checked)(&transfer->manifest, transfer->entry.file.name, &peer, &found))
        return FolderFail(job, "Could not read the peer file index.", 0);
    if (found && BEP_CALL(job, bep_version_compare)(&transfer->entry.file, &peer.file) != BEP_VERSION_NEWER)
        return true;
    if (!transfer->entry.file.deleted) {
        FileRef actual;
        StorageResult status = SD_CALL(job, storage_open_local)(&transfer->storage,
            transfer->entry.file.name, &actual);
        if (status == storageMissing) return true;
        if (status != storageOk) return FolderFail(job, SD_CALL(job, storage_error_text)(status), 0);
        VFSFileClose(actual);
    }
    scan->sendingLocal = true;
    ++transfer->uploads;
    job->lastOffer = TimGetTicks();
    return Advertise(job);
}

static Boolean DetectLocalDeletes(SyncJob *job)
{
    FolderTransfer *transfer = &job->transfer;
    LocalScan *scan = &transfer->local;
    ManifestEntry peer;
    ManifestResult kind = SD_CALL(job, manifest_next)(&scan->manifest, &transfer->entry);
    if (kind == manifestDone) {
        scan->deletionsChecked = true;
        SD_CALL(job, manifest_rewind)(&scan->manifest);
        return true;
    }
    if (kind == manifestSkip) return true;
    if (kind != manifestFile) return FolderFail(job, "Could not check Palm deletions.", 0);
    BepFile file = transfer->entry.file;
    if (file.deleted || file.type != BEP_REGULAR) return true;
    UInt32 key = scan->manifest.current | SCANNED_LOCAL_KEY;
    if (scan->scanOffsets &&
        (*ScannedSlot(scan->scanOffsets, key) & ~SCANNED_SKIP) == key) return true;
    FileRef existing;
    StorageResult result = SD_CALL(job, storage_open_local)(&transfer->storage, file.name, &existing);
    if (result == storageOk) {
        VFSFileClose(existing);
        return true;
    }
    if (result != storageMissing) return FolderFail(job, SD_CALL(job, storage_error_text)(result), 0);
    Boolean found;
    if (!SD_CALL(job, manifest_find_checked)(&transfer->manifest, file.name, &peer, &found))
        return FolderFail(job, "Could not check the peer version of a deleted file.", 0);
    if (!found || peer.file.deleted) return true;
    BepVersionOrder order = BEP_CALL(job, bep_version_compare)(&file, &peer.file);
    if (order != BEP_VERSION_EQUAL && order != BEP_VERSION_NEWER) return true;
    file.size = file.block_size = 0;
    file.deleted = 1;
    file.invalid = 0;
    file.modified_s = PalmUnixTime();
    file.modified_ns = 0;
    file.sequence = scan->sequence + 1;
    SD_CALL(job, manifest_begin_file)(&scan->manifest);
    if (!BEP_CALL(job, bep_version_advance)(&file, job->identity->fingerprint, file.modified_s) ||
        !SD_CALL(job, manifest_end_file)(&scan->manifest, &file) ||
        !SD_CALL(job, manifest_checkpoint)(&scan->manifest, LOCAL_INDEX_ID, file.sequence))
        return FolderFail(job, "Could not record the Palm deletion.", 0);
    scan->sequence = file.sequence;
    return true;
}

static Boolean BeginFolder(SyncJob *job)
{
    CloseServing(job);
    FolderTransfer *transfer = &job->transfer;
    const SyncFolder *folder = &job->folders[job->active];
    RemoteFolder *remote = &job->remote[job->active];
    if (!folder->binding)
        return FolderFail(job, "Choose this folder's SD card in Folders.", 0);
    if (!remote->offered)
        return FolderFail(job, remote->info.encrypted ?
            "Encrypted shares are unsupported." : "Folder is not shared with this Palm or is paused.", 0);
    StorageResult result = SD_CALL(job, storage_open)(&transfer->storage, folder->destination, folder->binding);
    if (result != storageOk) return FolderFail(job, SD_CALL(job, storage_error_text)(result), 0);
    transfer->storage.versioning = folder->versioning;
    transfer->storage.allowMissing = folder->direction == SYNC_SEND_RECEIVE;
    FileRef spool;
    result = SD_CALL(job, storage_spool_open)(&transfer->storage, &spool);
    if (result != storageOk) return FolderFail(job, SD_CALL(job, storage_error_text)(result), 0);
    /* The sequence is a sizing hint until the exact record count is
     * available. Give compressed index history and I/O buffers priority. */
    uint64_t target = remote->shared ? remote->peerSequence : remote->info.max_sequence;
    if (job->scanLocal && folder->direction != SYNC_RECEIVE_ONLY)
        AllocateManifestLinks(job, BEP_LZ4_CHUNKS * BEP_LZ4_CHUNK + RX_RECORD_SIZE +
                              SCANNED_BYTES(SCANNED_BITS), target > 768);
    uint64_t saved;
    if (!SD_CALL(job, manifest_open)(&transfer->manifest, spool, remote->info.index_id, target,
        &saved, &transfer->entries, job->manifestLinks))
        return FolderFail(job, "Could not open the SD index.", 0);
    transfer->firstPass = !remote->shared && folder->direction != SYNC_PREVIEW;
    if (!CompactAtOpen(job, false, remote->info.index_id, saved, &transfer->entries))
        return FolderFail(job, "Could not compact the peer index.", 0);
    if (remote->shared && saved != target)
        return Fail(job, "Saved SD index changed. Reconnecting.", 0);
    transfer->since = TimGetTicks();
    transfer->started = true;
    transfer->applyEnd = transfer->manifest.end;
    transfer->through = transfer->entries;
    if (remote->shared) {
        /* A scan still reconciles against the full peer index; only the
         * subsequent download traversal starts after the last applied entry. */
        if (!job->fullPass && remote->appliedEnd) {
            transfer->manifest.next = remote->appliedEnd;
            transfer->entries -= remote->appliedEntries;
        }
        SetIndexed(job, true);
        return true;
    }
    SetIndexed(job, saved == target);
    remote->shared = true;
    remote->peerIndexId = remote->info.index_id;
    remote->peerSequence = saved;
    if (!QueueCluster(job)) return false;
    UInt16 capacity;
    UInt8 *out = TxSpace(job, &capacity);
    return Queue(job, BEP_CALL(job, bep_encode_empty_index)(out, capacity, folder->id));
}

static Boolean BepStep(SyncJob *job)
{
    FolderTransfer *transfer = &job->transfer;
    if (job->txEnd) return WriteTls(job);
    if (job->parser.pending)
        return FeedBep(job, job->parser.pending, job->parser.pending_length);
    if (job->serving && Expired(job->servedAt, 2)) CloseServing(job);
    if (transfer->advertisedBlocks) {
        /* Finish the current frame before reading or starting another file. */
        UInt16 capacity;
        UInt8 *out = TxSpace(job, &capacity);
        while (transfer->advertisedBlocks && capacity >= BEP_INDEX_BLOCK_BYTES) {
            BepBlock block;
            UInt32 index = transfer->entry.blocks - transfer->advertisedBlocks;
            Manifest *source = transfer->local.sendingLocal ? &transfer->local.manifest :
                &transfer->manifest;
            if (!SD_CALL(job, manifest_block)(source, index, &block))
                return Fail(job, "Could not read the SD index.", 0);
            UInt16 size = BEP_CALL(job, bep_encode_index_block)(out, capacity, &block);
            if (!Queue(job, size)) return false;
            out += size;
            capacity -= size;
            --transfer->advertisedBlocks;
        }
        return true;
    }
    /* Do not open/apply files while an index frame has provisional entries. */
    if (job->readIndex) {
        if (Expired(job->lastRx, 45)) return Fail(job, "Index update stalled.", 0);
        return ReadTls(job);
    }
    if (job->presence || (job->keepOpen && job->active == job->count)) {
        if (!job->configured && Expired(job->since, 45))
            return Fail(job, "Peer did not open a Syncthing session.", 0);
        if (Expired(job->lastRx, 180))
            return Fail(job, "Idle connection timed out.", 0);
        if (job->configured && Expired(job->lastTx, 30)) {
            UInt16 capacity;
            UInt8 *out = TxSpace(job, &capacity);
            return Queue(job, BEP_CALL(job, bep_encode_ping)(out, capacity));
        }
        return ReadTls(job);
    }
    if (job->active == job->count) {
        if (job->lastOffer && !Expired(job->lastOffer, 300) &&
            (!Expired(job->lastOffer, 15) || (job->lastServed && !Expired(job->lastServed, 3))))
            return ReadTls(job);
        UInt16 capacity;
        UInt8 *out = TxSpace(job, &capacity);
        if (!Queue(job, BEP_CALL(job, bep_encode_close)(out, capacity, "Sync complete"))) return false;
        job->state = JOB_CLOSING;
        job->since = TimGetTicks();
        return true;
    }
    if (transfer->removed && !transfer->error)
        FolderFail(job, "SD card removed.", 0);
    if (transfer->error && !job->request) {
        transfer->done = true;
        return true;
    }
    if (!job->configured) {
        if (Expired(job->since, 45))
            return Fail(job, "No shared folder configuration received.", 0);
        return ReadTls(job);
    }
    if (!transfer->started) return BeginFolder(job);
    if (Expired(job->lastTx, 30)) {
        UInt16 capacity;
        UInt8 *out = TxSpace(job, &capacity);
        return Queue(job, BEP_CALL(job, bep_encode_ping)(out, capacity));
    }
    if (job->request) {
        if (Expired(job->responseSince, 180))
            return Fail(job, "Timed out reading a file block.", 0);
        return ReadTls(job);
    }
    if (!transfer->indexed) {
        if (Expired(transfer->since, 180) ||
            (Expired(transfer->since, 30) && Expired(job->lastRx, 30)))
            return FolderFail(job, "The initial index did not finish.", 0);
        return ReadTls(job);
    }
    if (job->keepOpen && Expired(job->lastPoll, 1)) {
        job->lastPoll = TimGetTicks();
        return ReadTls(job);
    }
    SyncDirection direction = job->folders[job->active].direction;
    if (direction != SYNC_RECEIVE_ONLY) {
        LocalScan *scan = &transfer->local;
        if (!scan->file) return PROFILE_STEP(job, StartLocal, localOpenTicks);
        if (job->scanLocal) {
            if (!scan->done) return PROFILE_STEP(job, ScanLocal, scanTicks);
            if (direction == SYNC_PREVIEW) { transfer->done = true; return true; }
            if (!scan->deletionsChecked) return PROFILE_STEP(job, DetectLocalDeletes, deleteTicks);
            if (!scan->replay) return PROFILE_STEP(job, ReplayLocal, replayTicks);
        }
    }
    transfer->local.sendingLocal = false;
    if (transfer->preparing) {
        EnsureRecordBuffer(job);
        return FilePrepared(job, SD_CALL(job, storage_file_prepare_step)(&transfer->storage,
            job->recordRx ? job->recordRx : job->rx,
            job->recordRx ? RX_RECORD_SIZE : sizeof(job->rx)));
    }
    if (transfer->downloading) {
        if (!transfer->readyToPublish) return NextBlock(job);
        /* Reused blocks need no peer response. Bind the hashes read from
         * the SD index back to the checked entry before publishing. */
        if (transfer->storage.previous && !transfer->publishing) {
            UInt8 version[32];
            SD_CALL(job, palm_sha256_final)(&transfer->storage.nativeHash, &transfer->blockList, version);
            if (MemCmp(version, transfer->entry.version, sizeof(version)) != 0)
                return BadBlockIndex(job);
        }
#ifdef PALMSYNCTHING_BENCHMARK
        UInt32 started = TimGetTicks();
#endif
        StorageResult result = transfer->storage.patch ?
            SD_CALL(job, storage_patch_finish_step)(&transfer->storage,
                job->recordRx ? job->recordRx : job->rx,
                job->recordRx ? RX_RECORD_SIZE : sizeof(job->rx)) :
            SD_CALL(job, storage_file_finish)(&transfer->storage);
#ifdef PALMSYNCTHING_BENCHMARK
        transfer->publishTicks += TimGetTicks() - started;
#endif
        transfer->publishing = result == storageChecking;
        if (transfer->publishing) return true;
        if (result != storageOk) return FolderFail(job, SD_CALL(job, storage_error_text)(result), 0);
        transfer->readyToPublish = transfer->downloading = false;
        ++transfer->downloaded;
        StrCopy(transfer->lastDownloaded, transfer->entry.file.name);
        CompleteEntry(job);
        if (!RememberInstalled(job) || transfer->error) return true;
        return Advertise(job);
    }
    return PROFILE_STEP(job, NextFile, applyTicks);
}

static SyncJob *Start(const SyncSettings *settings, const SyncIdentity *identity,
                      const SyncFolder *folders, UInt16 count, const Char **error)
{
#ifdef PALMSYNCTHING_BENCHMARK
    UInt32 started = TimGetTicks();
#endif
    SyncJob *job = MemPtrNew(sizeof(*job));
    if (!job) {
        *error = "Not enough Palm memory.";
        return NULL;
    }
    MemSet(job, sizeof(*job), 0);
#ifdef PALMSYNCTHING_BENCHMARK
    job->started = started;
#endif
    job->code = settings->code;
    job->settings = settings;
    job->identity = identity;
    job->folders = folders;
    job->count = count;
    job->presence = count == 0;
    job->scanLocal = true;
    job->socket = -1;
    job->timeout = (Int32)SysTicksPerSecond() / 12;
    if (!job->timeout) job->timeout = 1;
    SD_CALL(job, storage_init)(&job->transfer.storage);

    *error = OpenForPairing(&job->tls, settings->qualifiedRandomOnly);
    if (*error) goto fail;
    if (SysLibFind("Net.lib", &job->net) != errNone) {
        if (SysLibLoad(netLibType, netCreator, &job->net) != errNone) {
            *error = "NetLib is unavailable.";
            goto fail;
        }
        job->netLoaded = true;
    }
    UInt16 interfaceErrors = 0;
    Err err = NetLibOpen(job->net, &interfaceErrors);
    if (err != errNone && err != netErrAlreadyOpen) {
        *error = "NetLib could not open. Check Network prefs.";
        goto fail;
    }
    job->netOpen = true;
    job->since = TimGetTicks();
    return job;
fail:
    sync_free(job);
    return NULL;
}

SyncJob *sync_start(const SyncSettings *settings, const SyncIdentity *identity,
                    const SyncFolder *folders, UInt16 count, const Char **error)
{
    if (!count || count > SYNC_MAX_FOLDERS) {
        *error = "No folders selected.";
        return NULL;
    }
    return Start(settings, identity, folders, count, error);
}

SyncJob *sync_presence_start(const SyncSettings *settings, const SyncIdentity *identity,
                             const Char **error)
{
    return Start(settings, identity, NULL, 0, error);
}

SyncJob *sync_browse_start(const SyncSettings *settings, const SyncIdentity *identity,
                           SyncFolderOffer *offers, const Char **error)
{
    SyncJob *job = sync_presence_start(settings, identity, error);
    if (job) job->offers = offers;
    return job;
}

static __attribute__((noinline)) Boolean Connect(SyncJob *job)
{
    Err error = errNone;
    if (job->state == JOB_CONNECT) {
        job->socket = NetLibSocketOpen(job->net, netSocketAddrINET, netSocketTypeStream,
                                      netSocketProtoIPTCP, job->timeout, &error);
        if (job->socket < 0) return Fail(job, "Could not open TCP socket.", error);
        Int16 enabled = 1;
        if (NetLibSocketOptionSet(job->net, job->socket, netSocketOptLevelSocket,
                netSocketOptSockNonBlocking, &enabled, sizeof(enabled), job->timeout, &error) < 0)
            return Fail(job, "Could not configure TCP socket.", error);
    } else {
        NetFDSetType writes, exceptions;
        netFDZero(&writes);
        netFDZero(&exceptions);
        netFDSet(job->socket, &writes);
        netFDSet(job->socket, &exceptions);
        Int16 selected = NetLibSelect(job->net, job->socket + 1, NULL,
                                     &writes, &exceptions, job->timeout, &error);
        if (selected <= 0) {
            if ((selected == 0 || error == netErrTimeout) && !Expired(job->since, 15))
                return true;
            return Fail(job, "TCP connect timed out or failed.", error);
        }
        Err socketError = errNone;
        UInt16 size = sizeof(socketError);
        if (NetLibSocketOptionGet(job->net, job->socket, netSocketOptLevelSocket,
                netSocketOptSockErrorStatus, &socketError, &size, job->timeout, &error) < 0 ||
            socketError)
            return Fail(job, "Could not connect to the peer.", error ? error : socketError);
    }

    /* A writable socket with no pending error can still need NetLib to
     * finish the connect before we change the socket mode or send TLS. */
    NetSocketAddrINType address = { netSocketAddrINET, job->settings->port,
                                    job->settings->address };
    if (NetLibSocketConnect(job->net, job->socket, (NetSocketAddrType *)&address,
                           sizeof(address), job->timeout, &error) < 0 &&
        error != netErrSocketAlreadyConnected) {
        if (error != netErrWouldBlock && error != netErrAlreadyInProgress &&
            error != netErrSocketBusy)
            return Fail(job, "Could not connect to the peer.", error);
        if (Expired(job->since, 15)) return Fail(job, "TCP connect timed out or failed.", error);
        job->state = JOB_CONNECTING;
        return true;
    }
    UInt32 connectedAt = TimGetTicks();
    job->tcpTicks = connectedAt - job->since;
    job->since = connectedAt;
    Int16 disabled = 0;
    if (NetLibSocketOptionSet(job->net, job->socket, netSocketOptLevelSocket,
            netSocketOptSockNonBlocking, &disabled, sizeof(disabled), job->timeout, &error) < 0)
        return Fail(job, "Could not configure TLS socket.", error);
    job->state = JOB_TLS;
#ifdef PALMSYNCTHING_BENCHMARK
    job->tlsStarted = job->since;
#endif
    return true;
}

Boolean sync_step(SyncJob *job)
{
    job->waitingForTls = false;
    if (job->stop) {
        /* Before J1 we can cancel outright. Once committed, finish this
         * patch without requesting or advertising anything else. */
        FolderTransfer *transfer = &job->transfer;
        if (transfer->publishing && transfer->storage.patch && !transfer->storage.stageStarted &&
            !transfer->error) {
            StorageResult result = SD_CALL(job, storage_patch_finish_step)(&transfer->storage,
                job->recordRx ? job->recordRx : job->rx,
                job->recordRx ? RX_RECORD_SIZE : sizeof(job->rx));
            if (result == storageChecking) return true;
            if (result != storageOk) FolderFail(job, SD_CALL(job, storage_error_text)(result), 0);
        }
        job->finish = true;
        return false;
    }
    switch (job->state) {
    case JOB_CONNECT:
    case JOB_CONNECTING:
        return Connect(job);
    case JOB_TLS:
    case JOB_HANDSHAKE:
        return TlsHandshake(job, job->state == JOB_TLS);
    case JOB_BEP:
    {
        Boolean running = BepStep(job);
#ifdef PALMSYNCTHING_BENCHMARK
        if (job->transfer.indexed && job->waitingForTls) ++job->transfer.fileTlsStalls;
#endif
        return running;
    }
    case JOB_CLOSING:
        if (job->txEnd && !Expired(job->since, 2)) return WriteTls(job);
        job->finish = true;
        return false;
    }
    return false;
}

void sync_enable_index(SyncJob *job, UInt16 generation)
{
    job->indexId = ((uint64_t)TimGetSeconds() << 32) | (TimGetTicks() << 8) |
        (generation & 255);
}

void sync_keep_open(SyncJob *job, UInt16 generation)
{
    sync_enable_index(job, generation);
    job->keepOpen = true;
}

Boolean sync_folder_finished(const SyncJob *job)
{
    return job->transfer.done;
}

#ifdef PALMSYNCTHING_BENCHMARK
static void SaveBenchmark(const SyncJob *job);
#endif

void sync_next_folder(SyncJob *job)
{
#ifdef PALMSYNCTHING_BENCHMARK
    SaveBenchmark(job);
    if (job->active + 1 < job->count) {
        job->beforeFolder.structSize = PALM_TLS_SESSION_PROFILE_SIZE;
        PalmTlsLibGetSessionProfile(job->tls.ref, job->session, &job->beforeFolder);
        job->started = job->tlsStarted = job->tlsDone = TimGetTicks();
    }
#endif
    RemoteFolder *remote = &job->remote[job->active];
    if (!job->transfer.error) {
        remote->appliedEnd = job->transfer.applyEnd;
        remote->appliedEntries = job->transfer.through;
    }
    CloseLocal(&job->transfer.local);
    SD_CALL(job, storage_close)(&job->transfer.storage);
    if (job->manifestLinks) {
        MemPtrFree(job->manifestLinks);
        job->manifestLinks = NULL;
    }
    MemSet(&job->transfer, sizeof(job->transfer), 0);
    ++job->active;
}

Int16 sync_live_folder(const SyncJob *job, UInt16 scan)
{
    if (!job || !job->keepOpen) return -1;
    for (UInt16 i = 0; i < job->count; ++i)
        if (job->remote[i].shared && job->remote[i].offered &&
            (job->remote[i].pending ||
             ((scan & (1U << i)) && job->folders[i].direction == SYNC_SEND_RECEIVE))) return i;
    return -1;
}

Boolean sync_live_ready(const SyncJob *job, UInt16 folder)
{
    return job && job->keepOpen && !job->readIndex && !job->responseSize && !job->parser.pending &&
        folder < job->count && job->remote[folder].shared && job->remote[folder].offered;
}

void sync_live_run(SyncJob *job, UInt16 folder, Boolean scan, Boolean full)
{
    job->active = folder;
    job->remote[folder].pending = false;
    job->scanLocal = scan;
    job->fullPass = full;
}

void sync_live_idle(SyncJob *job)
{
    job->active = job->count;
}

void sync_stop(SyncJob *job)
{
    job->stop = true;
}

void sync_card_removed(SyncJob *job, UInt16 volume)
{
    if (job->responseFile && job->responseVolume == volume) {
        job->responseFile = vfsInvalidFileRef;
        sync_stop(job);
    }
    if (job->indexStorage.volume == volume) {
        job->serving = 0;
        job->servedLocal.file = vfsInvalidFileRef;
        SD_CALL(job, storage_on_unmount)(&job->indexStorage, volume);
        job->incoming = NULL;
    }
    if (job->keepOpen) sync_stop(job);
    FolderTransfer *transfer = &job->transfer;
    if (transfer->storage.volume != volume) return;
    if (job->incoming == &transfer->manifest) job->incoming = NULL;
    transfer->local.file = transfer->local.input = vfsInvalidFileRef;
    transfer->local.depth = 0;
    SD_CALL(job, storage_on_unmount)(&transfer->storage, volume);
    transfer->removed = true;
    FolderFail(job, "SD card removed.", 0);
    if (job->keepOpen || transfer->advertisedBlocks) sync_stop(job);
}

void sync_status(const SyncJob *job, Char *out)
{
    const FolderTransfer *transfer = &job->transfer;
    if (job->error) {
        if (job->tlsStatus)
            StrPrintF(out, "%s (%u/%d)", job->error, job->tlsStatus, job->detail);
        else if (job->detail)
            StrPrintF(out, "%s (%d)", job->error, job->detail);
        else
            StrCopy(out, job->error);
    } else if (transfer->error) {
        if (transfer->detail)
            StrPrintF(out, "%s (%d)", transfer->error, transfer->detail);
        else StrCopy(out, transfer->error);
    } else if (job->stop) {
        StrCopy(out, "Stopped.");
    } else if (transfer->done || job->finish) {
        if (job->active < job->count && job->folders[job->active].direction == SYNC_PREVIEW) {
            StrPrintF(out, "Preview complete.\n%lu to send, %lu conflicts",
                transfer->uploads, transfer->conflicts);
        } else if (transfer->uploads) {
            StrPrintF(out, "%lu offered, %lu downloaded\n%lu skipped, %lu conflicts",
                transfer->uploads, transfer->downloaded, transfer->skipped, transfer->conflicts);
        } else if (transfer->skipped || transfer->conflicts) {
            StrPrintF(out, "%lu downloaded, %lu unchanged\n%lu skipped, %lu conflicts",
                transfer->downloaded, transfer->unchanged, transfer->skipped, transfer->conflicts);
        } else {
            StrPrintF(out, "Sync complete.\n%lu downloaded, %lu unchanged",
                transfer->downloaded, transfer->unchanged);
        }
    } else if (job->state <= JOB_CONNECTING) {
        StrCopy(out, "Connecting...");
    } else if (job->state <= JOB_HANDSHAKE) {
        StrCopy(out, "Verifying peer...");
    } else if (!transfer->started) {
        StrCopy(out, "Opening shared folder...");
    } else if (!transfer->indexed) {
        StrCopy(out, "Reading shared folder index...");
    } else if (transfer->downloading) {
        StrCopy(out, transfer->readyToPublish ? "Saving to SD..." :
            transfer->copying ? "Checking SD blocks..." : "Downloading...");
    } else {
        StrCopy(out, "Checking files...");
    }
}

Boolean sync_peer_connected(const SyncJob *job)
{
    return job->configured && !job->finish;
}

UInt16 sync_offer_count(const SyncJob *job)
{
    return job->offerCount;
}

void sync_progress(const SyncJob *job, SyncProgress *progress)
{
    const FolderTransfer *transfer = &job->transfer;
    MemSet(progress, sizeof(*progress), 0);
    progress->peerName = job->peerName;
    progress->authenticated = sync_peer_connected(job);
    progress->labelsChanged = job->labelsChanged;
    progress->hasTotal = transfer->indexed;
    progress->completed = transfer->done && !transfer->error && !job->error && !job->stop;
    progress->partial = transfer->skipped || transfer->conflicts;
    progress->checked = transfer->processed;
    progress->total = transfer->entries;
    progress->lastDownloaded = transfer->lastDownloaded;
    if (job->finish || transfer->done || transfer->error) return;
    const LocalScan *scan = &transfer->local;
    if (job->scanLocal && scan->file && !scan->done) {
        progress->scanning = true;
        progress->scannedFiles = scan->scannedFiles;
        if (scan->input) progress->file = scan->path;
    } else if (transfer->preparing || transfer->downloading) {
        progress->file = transfer->entry.file.name;
        progress->transferring = transfer->downloading;
        progress->fileSize = (UInt32)transfer->entry.file.size;
        progress->fileBytes = transfer->readyToPublish ? progress->fileSize :
            transfer->downloading ? (UInt32)transfer->block.offset + transfer->blockReceived : 0;
    }
}

SyncPhase sync_phase(const SyncJob *job)
{
    if (job->state <= JOB_HANDSHAKE || job->state == JOB_CLOSING)
        return syncPhaseConnect;
    if (!job->transfer.indexed) return syncPhaseIndex;
    if (job->transfer.downloading || job->responseSize || job->transfer.local.sendingLocal)
        return syncPhaseTransfer;
    return syncPhaseCheck;
}

Boolean sync_report(const SyncJob *job, Char *out)
{
    const FolderTransfer *transfer = &job->transfer;
    if (job->error && (job->state == JOB_TLS || job->state == JOB_HANDSHAKE)) {
        sync_status(job, out);
        StrPrintF(out + StrLen(out), "\nLast NetLib error: 0x%04x\nClock: %u ticks/sec\n"
            "TCP connect: %lu ticks\nTCP to TLS: %lu ticks\nFirst TLS call: %lu ticks\n"
            "TLS load: %lu ticks\nTCP to failure: %lu ticks",
            job->tlsNetError, SysTicksPerSecond(), job->tcpTicks, job->tlsStartDelay,
            job->tlsOpenTicks, job->tlsLoadTicks, job->tlsElapsedTicks);
        return true;
    }
    if (job->active < job->count && job->folders[job->active].direction == SYNC_PREVIEW) {
        StrPrintF(out, "%lu files to send\n%lu conflicts\n\n%s",
            transfer->uploads, transfer->conflicts, transfer->issuePaths);
        return true;
    }
    if (!transfer->skipped && !transfer->conflicts) return false;
    UInt16 length = StrPrintF(out,
        "Conflicts: %lu (case: %lu)\n"
        "Symlinks: %lu\nUnsupported paths: %lu\nFiles too large: %lu\n"
        "Invalid entries: %lu\nFiles unavailable on peer: %lu\n\n%s",
        transfer->conflicts, transfer->caseCollisions, transfer->symlinks, transfer->unsafePaths,
        transfer->tooLarge, transfer->invalidFiles, transfer->changedRemote, transfer->issuePaths);
    UInt32 count = transfer->conflicts + transfer->skipped;
    UInt32 other = count > transfer->namedIssues ? count - transfer->namedIssues : 0;
    if (other && length + 24 < SYNC_REPORT_SIZE)
        StrPrintF(out + length, "\n%lu more", other);
    return true;
}

Int32 sync_event_timeout(const SyncJob *job)
{
    if (!job) return evtWaitForever;
    if ((job->presence || job->active == job->count) && job->configured && job->waitingForTls)
        return SysTicksPerSecond() / 2;
    /* After the index, poll UI events without sleeping while file work can
     * advance. A TLS stall restores the one-tick backoff until progress. */
    return job->transfer.indexed && !job->waitingForTls ? 0 : 1;
}

#ifdef PALMSYNCTHING_BENCHMARK
void sync_benchmark_event_wait(SyncJob *job, UInt32 ticks)
{
    FolderTransfer *transfer = &job->transfer;
    if (transfer->preparing) transfer->checkEventTicks += ticks;
    else if (transfer->downloading) transfer->downloadEventTicks += ticks;
    if (transfer->indexed) {
        if (job->waitingForTls) transfer->fileBlockedEventTicks += ticks;
        else transfer->fileReadyEventTicks += ticks;
    }
}

static void SaveBenchmark(const SyncJob *job)
{
    const FolderTransfer *transfer = &job->transfer;
    if (job->error || job->stop || transfer->error || transfer->skipped ||
        transfer->conflicts) return;
    UInt32 finished = TimGetTicks();
    PalmTlsSessionProfile profile = { .structSize = PALM_TLS_SESSION_PROFILE_SIZE };
    if (PalmTlsLibGetSessionProfile(job->tls.ref, job->session, &profile) != errNone ||
        !profile.handshake.complete) return;
    Char record[960];
    /* The fixed workload fits a 32-bit byte count on Palm OS. */
    StrPrintF(record,
        "%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu"
        ",%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu",
        (UInt32)SysTicksPerSecond(), job->tlsStarted - job->started,
        job->tlsDone - job->tlsStarted, transfer->indexDone - job->tlsDone,
        finished - transfer->indexDone, finished - job->started,
        transfer->downloaded, transfer->unchanged, transfer->blocks, (UInt32)transfer->bytes,
        transfer->storage.readTicks, transfer->storage.hashTicks, transfer->checkEventTicks,
        transfer->storage.readCalls, transfer->downloadReadTicks, transfer->storage.writeTicks,
        transfer->storage.writeHashTicks, transfer->downloadEventTicks,
        transfer->publishTicks, transfer->fileReadyEventTicks, transfer->fileBlockedEventTicks,
        transfer->fileTlsStalls);
    UInt16 at = StrLen(record);
    for (UInt16 i = 0; i < palmTlsHsPhaseCount; ++i)
        at += StrPrintF(record + at, ",%lu", job->active ? 0UL : profile.handshake.ticks[i]);
    at += StrPrintF(record + at, ",%lu,%lu,%lu,%lu,%lu,%lu", transfer->downloadReadCalls,
        profile.postHandshake.ticks[palmTlsHsNetwork] - job->beforeFolder.postHandshake.ticks[palmTlsHsNetwork],
        profile.postHandshake.calls[palmTlsHsNetwork] - job->beforeFolder.postHandshake.calls[palmTlsHsNetwork],
        profile.postHandshake.ticks[palmTlsHsRecord] - job->beforeFolder.postHandshake.ticks[palmTlsHsRecord],
        profile.postHandshake.calls[palmTlsHsRecord] - job->beforeFolder.postHandshake.calls[palmTlsHsRecord],
        profile.postHandshake.ticks[palmTlsHsOther] - job->beforeFolder.postHandshake.ticks[palmTlsHsOther]);
    at += StrPrintF(record + at, ",%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu",
        transfer->scanTicks, transfer->scanReadTicks, transfer->scanHashTicks,
        transfer->scanStageTicks, transfer->scanCompareTicks, transfer->scanReads,
        transfer->scanBytes, transfer->local.scannedFiles, transfer->localOpenTicks,
        transfer->deleteTicks, transfer->replayTicks, transfer->applyTicks,
        transfer->fileBeginTicks, transfer->uploads, transfer->scanIndexTicks);
    at += StrPrintF(record + at, ",%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu",
        transfer->deferredBytes, transfer->scanBlockBytes,
        transfer->storage.checkBytes, transfer->storage.reuseBytes, transfer->storage.combinedBytes,
        transfer->storage.stagedBytes, transfer->knownChangedBytes, transfer->storage.undoBytes,
        transfer->storage.inplaceBytes, transfer->storage.patchReadBytes);
    const PalmStorage *sd = &transfer->storage;
    at += StrPrintF(record + at, ",%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu",
        sd->journalWriteTicks, sd->journalCheckTicks, sd->journalRenameTicks,
        sd->journalCleanupTicks, sd->catalogLookupTicks, sd->catalogAppendTicks,
        sd->patchCheckTicks, sd->patchApplyTicks, sd->patchVerifyTicks, finished);
    StrPrintF(record + at, ",%lu,%lu,%lu,%lu,%lu,%lu\n", sd->catalogHits, sd->catalogOpens,
        sd->catalogReads, sd->verifiedRenames, sd->directoryProbes, sd->patchPrefixBytes);
    Char path[STORAGE_ROOT_MAX + sizeof("/PSYNC.BEN")];
    StrPrintF(path, "%s/PSYNC.BEN", transfer->storage.root);
    FileRef file;
    UInt32 written;
    if (transfer->bytes <= UINT32_MAX && VFSFileOpen(transfer->storage.volume, path,
            vfsModeWrite | vfsModeCreate | vfsModeTruncate, &file) == errNone) {
        VFSFileWrite(file, StrLen(record), record, &written);
        VFSFileClose(file);
    }
}
#endif

static void FreeJob(SyncJob *job, Boolean closeNetwork)
{
    CloseServing(job);
    CloseLocal(&job->transfer.local);
    if (job->session) {
        PalmTlsSessionIoResult result = { .structSize = sizeof(result) };
        if (job->state == JOB_CLOSING && job->finish && !job->error && !job->stop)
            PalmTlsLibSessionClose(job->tls.ref, job->session, &result);
        else
            PalmTlsLibSessionCancel(job->tls.ref, job->session, &result);
    }
    if (job->socket >= 0) {
        Err error = errNone;
        NetLibSocketClose(job->net, job->socket, job->timeout, &error);
    }
    if (job->netOpen) NetLibClose(job->net, closeNetwork);
    if (job->netLoaded) SysLibRemove(job->net);
    sync_close_random(&job->tls);
    SD_CALL(job, storage_close)(&job->transfer.storage);
    SD_CALL(job, storage_close)(&job->indexStorage);
    if (job->recordRx) MemPtrFree(job->recordRx);
    if (job->manifestLinks) MemPtrFree(job->manifestLinks);
    for (UInt16 i = 0; i < BEP_LZ4_CHUNKS; ++i)
        if (job->parser.history[i]) MemPtrFree(job->parser.history[i]);
    if (job->responseFile) VFSFileClose(job->responseFile);
    MemPtrFree(job);
}

void sync_free(SyncJob *job)
{
    FreeJob(job, false);
}

void sync_free_scheduled(SyncJob *job)
{
    FreeJob(job, true);
}
