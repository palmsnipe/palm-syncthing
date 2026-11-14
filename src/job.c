#include "job.h"
#include "bep.h"
#include "manifest.h"
#include "resource.h"
#include <NetMgr.h>

#define RX_SIZE 4096
#define RX_RECORD_SIZE 16384
#define RX_HEAP_RESERVE (64UL * 1024)
#define TX_SIZE 2048
#define PALM_UNIX_EPOCH 2082844800UL

typedef enum {
    JOB_CONNECT, JOB_CONNECTING, JOB_TLS, JOB_HANDSHAKE, JOB_BEP, JOB_CLOSING
} JobState;

typedef struct {
    BepClusterFolder info;
    Boolean seen, offered;
} RemoteFolder;

typedef struct {
    PalmStorage storage;
    Manifest manifest;
    const Char *error;
    Int16 detail;
    UInt32 since;
    Boolean started, done, indexed, gotIndex, collecting;
    uint64_t lastSequence, batchSequence;
    ManifestEntry entry;
    BepBlock block;
    Sha256 blockHash;
    UInt32 blockNumber, blockReceived;
    Boolean preparing, downloading, readyToPublish, removed;
    UInt32 entries, processed;
    Char lastDownloaded[BEP_PATH_MAX + 1];
    UInt32 downloaded, unchanged, skipped, conflicts;
    UInt32 unsafePaths, caseCollisions, symlinks, tooLarge, invalidFiles, changedRemote;
#ifdef PALMSYNCTHING_BENCHMARK
    UInt32 indexDone, blocks, checkEventTicks;
    UInt32 downloadEventTicks, downloadReadTicks, publishTicks;
    UInt32 fileReadyEventTicks, fileBlockedEventTicks, fileTlsStalls;
    UInt32 downloadReadCalls;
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
    JobState state;
    UInt32 since, lastRx, lastTx, responseSince;
    Int32 timeout;
    const Char *error;
    UInt16 tlsStatus;
    Int16 detail;
    Boolean stop, finish, configured, presence;
    Boolean waitingForTls;
    const SyncFolder *folders;
    UInt16 count, active;
    RemoteFolder remote[SYNC_MAX_FOLDERS];
    FolderTransfer transfer;
    BepParser parser;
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
    Boolean triedRecordRx;
};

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

static const Char *OpenForPairing(SyncRandom *tls)
{
    UInt32 caps = 0;
    const Char *error = TlsOpen(tls, &caps);
    if (error) return error;
    UInt32 randomCaps = PALM_TLS_CAP_QUALIFIED_RANDOM | PALM_TLS_CAP_STYLUS_RANDOM;
#ifdef PALMSYNCTHING_EMULATOR_TEST
    randomCaps |= PALM_TLS_CAP_TEST_RANDOM;
#endif
    if (!(caps & randomCaps)) {
        sync_close_random(tls);
        return syncRandomNeeded;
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
    const Char *error = NULL;
    if (!(caps & PALM_TLS_CAP_STYLUS_SEED)) {
        error = "Install PalmTLS with stylus support.";
    } else {
        UInt16 status;
        if (PalmTlsLibSeedFromStylus(tls->ref, samples, count, &status) != errNone ||
            status != palmTlsStatusOk)
            error = "Try again and vary your drawing.";
    }
    if (error && !wasOpen) sync_close_random(tls);
    return error;
}

const Char *sync_generate_identity(SyncIdentity *identity)
{
    SyncRandom tls = {0};
    const Char *error = OpenForPairing(&tls);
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

static Boolean Fail(SyncJob *job, const Char *error, Int16 detail)
{
    job->error = error;
    job->detail = detail;
    job->finish = true;
    return false;
}

/* A folder failure leaves TLS usable. Finish the folder after any outstanding
 * response has been consumed, with no further writes to its files. */
static Boolean FolderFail(SyncJob *job, const Char *error, Int16 detail)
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

static Boolean QueueCluster(SyncJob *job, const Char *folder)
{
    UInt16 capacity;
    UInt8 *out = TxSpace(job, &capacity);
    return Queue(job, bep_encode_cluster(out, capacity, folder,
        job->identity->fingerprint, job->settings->peer));
}

static void IndexWriteFailed(SyncJob *job)
{
    Err error = job->transfer.manifest.error;
    FolderFail(job, error == vfsErrVolumeFull ? "SD card is full." :
        "Could not write the SD index.", (Int16)error);
    job->transfer.collecting = false;
}

static void CompleteEntry(SyncJob *job)
{
    ++job->transfer.processed;
}

static void SetIndexed(SyncJob *job, Boolean indexed)
{
    job->transfer.indexed = indexed;
#ifdef PALMSYNCTHING_BENCHMARK
    if (indexed) job->transfer.indexDone = TimGetTicks();
#endif
}

static Boolean RequestBlock(SyncJob *job)
{
    FolderTransfer *transfer = &job->transfer;
    if (!manifest_block(&transfer->manifest, transfer->blockNumber, &transfer->block))
        return FolderFail(job, "Could not read SD index.", 0);

    sha256_init(&transfer->blockHash);
    transfer->blockReceived = 0;
    if (!transfer->block.size) {
        UInt8 digest[32];
        sha256_final(&transfer->blockHash, digest);
        if (transfer->entry.file.size || transfer->entry.blocks != 1 ||
            MemCmp(digest, transfer->block.hash, sizeof(digest)) != 0)
            return FolderFail(job, "Empty file block has an invalid hash.", 0);
        transfer->readyToPublish = true;
        return true;
    }

    UInt16 capacity;
    UInt8 *out = TxSpace(job, &capacity);
    if (++job->requestId > 0x7fffffffUL) job->requestId = 1;
    if (!Queue(job, bep_encode_request(out, capacity, job->requestId,
            job->folders[job->active].id, transfer->entry.file.name,
            transfer->blockNumber, &transfer->block)))
        return false;
    job->request = job->requestId;
    job->responseSince = TimGetTicks();
    return true;
}

static int ReceiveFolder(SyncJob *job, const BepSharedFolder *shared)
{
    for (UInt16 i = 0; i < job->count; ++i) {
        if (StrCompare(job->folders[i].id, shared->id) != 0) continue;
        RemoteFolder *remote = &job->remote[i];
        if (remote->seen) return 1;
        if (i == job->active && job->transfer.started && remote->offered &&
            (remote->info.index_id != shared->folder.index_id ||
             remote->info.max_sequence != shared->folder.max_sequence)) {
            FolderFail(job, "Share changed. Run sync again.", 0);
            job->transfer.collecting = false;
        }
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
        remote->offered = remote->seen && remote->info.has_local && remote->info.has_peer &&
                          !remote->info.paused && !remote->info.encrypted;
        remote->seen = false;
        if (i == job->active && job->transfer.started && !remote->offered) {
            FolderFail(job, "Folder is no longer shared with this Palm.", 0);
            job->transfer.collecting = false;
        }
    }
    job->configured = true;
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
        /* The first config opens BEP without starting index streams. After
         * reading the peer's offers, advertise one folder at a time so only
         * its SD card and manifest need to be open. */
        return QueueCluster(job, NULL) ? 0 : 1;
    case BEP_CLUSTER_FOLDER:
        return ReceiveFolder(job, data);
    case BEP_CLUSTER:
        return ReceiveCluster(job, data);
    case BEP_INDEX_BEGIN:
        if (!job->configured) break;
        transfer->collecting = transfer->started && !transfer->indexed &&
                               !transfer->error && !transfer->removed;
        transfer->batchSequence = 0;
        return 0;
    case BEP_FILE_BEGIN: {
        if (!transfer->collecting || transfer->removed) return 0;
        const BepIndex *index = data;
        /* Index messages already in flight for the previous share can arrive here. */
        if (index->folder_seen && (!index->folder_valid ||
            StrCompare(index->folder, job->folders[job->active].id) != 0))
            transfer->collecting = false;
        if (transfer->collecting && !manifest_begin_file(&transfer->manifest))
            IndexWriteFailed(job);
        return 0;
    }
    case BEP_BLOCK:
        if (transfer->collecting && !transfer->removed && !manifest_add_block(&transfer->manifest, data))
            IndexWriteFailed(job);
        return 0;
    case BEP_FILE_END: {
        if (!transfer->collecting || transfer->removed) return 0;
        const BepFile *file = data;
        if (file->sequence <= transfer->batchSequence ||
            file->sequence <= transfer->lastSequence) break;
        transfer->batchSequence = file->sequence;
        if (manifest_end_file(&transfer->manifest, file))
            ++transfer->entries;
        else IndexWriteFailed(job);
        return 0;
    }
    case BEP_INDEX_END: {
        const BepIndex *index = data;
        if (!transfer->started) return 0;
        if (!index->folder_seen) break;
        if (!index->folder_valid || StrCompare(index->folder, job->folders[job->active].id) != 0) {
            /* Never publish a provisional manifest with entries from the wrong folder. */
            if (transfer->batchSequence) break;
            return 0;
        }
        if (!transfer->collecting) return 0;
        transfer->collecting = false;
        if (transfer->gotIndex != (index->update != 0) ||
            (index->update && index->prev_sequence != transfer->lastSequence) ||
            index->last_sequence != transfer->batchSequence)
            break;
        transfer->gotIndex = true;
        transfer->lastSequence = index->last_sequence;
        SetIndexed(job, transfer->lastSequence >= job->remote[job->active].info.max_sequence);
        return 0;
    }
    case BEP_RESPONSE_BEGIN:
        if (!job->request) break;
        return 0;
    case BEP_RESPONSE_DATA: {
        if (!job->request) break;
        if (transfer->error || transfer->removed) return 0;
        if (length > transfer->block.size - transfer->blockReceived) break;
        /* The file digest starts at the first block, so one hash is enough
         * until the next block starts with a fresh state. */
        Sha256 *blockHash = transfer->blockNumber ? &transfer->blockHash : NULL;
        StorageResult result = storage_file_write(&transfer->storage, data, length, blockHash);
        if (result != storageOk) FolderFail(job, storage_error_text(result), 0);
        else transfer->blockReceived += length;
        return 0;
    }
    case BEP_RESPONSE_END: {
        const BepResponse *response = data;
        if (!job->request || response->id != job->request) break;
        job->request = 0;
        if (transfer->error || transfer->removed) return 0;
        if (response->code != BEP_RESPONSE_OK) {
            storage_file_abort(&transfer->storage);
            ++transfer->skipped;
            ++transfer->changedRemote;
            transfer->downloading = false;
            CompleteEntry(job);
            return 0;
        }
        if (response->data_size != transfer->block.size ||
            transfer->blockReceived != transfer->block.size) break;
        UInt8 digest[32];
        if (transfer->blockNumber)
            sha256_final(&transfer->blockHash, digest);
        else
            storage_file_prefix_digest(&transfer->storage, digest);
        if (MemCmp(digest, transfer->block.hash, sizeof(digest)) != 0) {
            FolderFail(job, "Block hash mismatch. File was not installed.", 0);
            return 0;
        }
        ++transfer->blockNumber;
#ifdef PALMSYNCTHING_BENCHMARK
        ++transfer->blocks;
        transfer->bytes += transfer->blockReceived;
#endif
        transfer->readyToPublish = transfer->blockNumber == transfer->entry.blocks;
        return 0;
    }
    case BEP_REQUEST:
        out = TxSpace(job, &capacity);
        return Queue(job, bep_encode_error(out, capacity,
            ((const BepIncomingRequest *)data)->id, BEP_RESPONSE_NO_FILE)) ? 0 : 1;
    case BEP_PING:
        return 0;
    case BEP_CLOSE:
        Fail(job, "The Syncthing peer closed the connection.", 0);
        return 1;
    }
    Fail(job, "Unexpected or malformed Syncthing message.", 0);
    return 1;
}

static Boolean BeginBep(SyncJob *job)
{
#ifdef PALMSYNCTHING_BENCHMARK
    job->tlsDone = TimGetTicks();
#endif
    bep_parser_init(&job->parser, job->identity->fingerprint, job->settings->peer, Receive, job);
    UInt32 now = TimGetSeconds();
    int64_t unixTime = now >= PALM_UNIX_EPOCH ? now - PALM_UNIX_EPOCH : 0;
    unixTime -= ((Int16)PrefGetPreference(prefTimeZone) +
        (Int16)PrefGetPreference(prefDaylightSavingAdjustment)) * 60L;
    UInt16 capacity;
    UInt8 *out = TxSpace(job, &capacity);
    int64_t timestamp = unixTime * INT64_C(1000000000) + TimGetTicks();
    if (timestamp == 0) timestamp = 1;
    if (!Queue(job, bep_encode_hello(out, capacity, "PalmSyncthing", AppVersionText, timestamp)))
        return false;
    job->state = JOB_BEP;
    job->lastRx = job->lastTx = job->since = TimGetTicks();
    return true;
}

static Boolean TlsHandshake(SyncJob *job, Boolean first)
{
    PalmTlsSessionOpenResult result = { .structSize = sizeof(result) };
    Err error;
    if (first) {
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
        job->session = result.sessionId;
    } else {
        PalmTlsSessionIoParams params = {
            .structSize = sizeof(params), .sessionId = job->session,
            .timeoutTicks = job->timeout, .options = PALM_TLS_IO_COOPERATIVE
        };
        error = PalmTlsLibSessionHandshake(job->tls.ref, &params, &result);
    }
    if (error == errNone && result.status == palmTlsStatusOk) return BeginBep(job);
    if (error == errNone && result.status == palmTlsStatusWouldBlock &&
        !Expired(job->since, 30)) {
        job->state = JOB_HANDSHAKE;
        return true;
    }
    job->tlsStatus = result.status;
    if (result.status == palmTlsStatusPeerMismatch)
        return Fail(job, "Peer certificate does not match its Device ID.", 0);
    if (result.status == palmTlsStatusRandomUnavailable)
        return Fail(job, syncRandomNeeded, 0);
    return Fail(job, "TLS handshake failed.", error ? (Int16)error : result.tlsError);
}

static Boolean WriteTls(SyncJob *job)
{
    PalmTlsSessionIoParams params = {
        .structSize = sizeof(params), .sessionId = job->session,
        .bufferP = job->tx + job->txAt, .length = job->txEnd - job->txAt,
        .timeoutTicks = job->timeout, .options = PALM_TLS_IO_COOPERATIVE
    };
    PalmTlsSessionIoResult result = { .structSize = sizeof(result) };
    Err error = PalmTlsLibSessionWrite(job->tls.ref, &params, &result);
    if (error != errNone || (result.status != palmTlsStatusOk &&
                            result.status != palmTlsStatusWouldBlock)) {
        job->tlsStatus = result.status;
        return Fail(job, "TLS write failed.", error ? (Int16)error : result.tlsError);
    }
    if (result.transferred > params.length) return Fail(job, "Invalid TLS write count.", 0);
    if (result.transferred) {
        job->txAt += (UInt16)result.transferred;
        job->lastTx = TimGetTicks();
        if (job->txAt == job->txEnd) job->txAt = job->txEnd = 0;
    } else if (Expired(job->lastTx, 35)) {
        return Fail(job, "Timed out writing to the peer.", 0);
    } else {
        job->waitingForTls = true;
    }
    return true;
}

static Boolean ReadTls(SyncJob *job)
{
    if (job->request && !job->triedRecordRx) {
        UInt32 freeBytes, largest;
        job->triedRecordRx = true;
        /* Allocate after the handshake and index, when PalmTLS already has
         * its receive buffer. Keep room for VFS and UI allocations. */
        if (MemHeapFreeBytes(MemPtrHeapID(job), &freeBytes, &largest) == errNone &&
            freeBytes >= RX_RECORD_SIZE + RX_HEAP_RESERVE && largest >= RX_RECORD_SIZE)
            job->recordRx = MemPtrNew(RX_RECORD_SIZE);
    }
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
    BepStatus status = bep_parser_feed(&job->parser, buffer, (UInt16)result.transferred);
    if (status == BEP_OK) return true;
    if (job->error) return false;
    if (status == BEP_COMPRESSED)
        return Fail(job, "Set device compression to Never in Syncthing.", 0);
    return Fail(job, "Malformed Syncthing message.", status);
}

static Boolean FilePrepared(SyncJob *job, StorageResult result)
{
    FolderTransfer *transfer = &job->transfer;
    transfer->preparing = result == storageChecking;
    if (transfer->preparing) return true;
    if (result == storageOk) {
        transfer->downloading = true;
        transfer->blockNumber = 0;
        return RequestBlock(job);
    }
    if (result == storageUnchanged) ++transfer->unchanged;
    else if (result == storageConflict) ++transfer->conflicts;
    else if (result == storageUnsafePath) {
        ++transfer->skipped;
        ++transfer->unsafePaths;
    }
    else return FolderFail(job, storage_error_text(result), 0);
    CompleteEntry(job);
    return true;
}

static Boolean NextFile(SyncJob *job)
{
    FolderTransfer *transfer = &job->transfer;
    ManifestResult next = manifest_next(&transfer->manifest, &transfer->entry);
    switch (next) {
    case manifestDone:
        transfer->done = true;
        return true;
    case manifestIo:
        return FolderFail(job, "Could not read SD index.", 0);
    case manifestSkip:
        CompleteEntry(job);
        return true;
    case manifestCollision:
        ++transfer->conflicts;
        ++transfer->caseCollisions;
        CompleteEntry(job);
        return true;
    case manifestFile:
        break;
    }

    const BepFile *file = &transfer->entry.file;
    if (file->deleted) {
        CompleteEntry(job);
        return true;
    }
    if (!transfer->entry.usable || file->encrypted ||
        file->invalid || (file->type != BEP_REGULAR && file->type != BEP_DIRECTORY)) {
        ++transfer->skipped;
        if (!file->name_valid || !storage_path_valid(file->name)) ++transfer->unsafePaths;
        else if (file->invalid || file->encrypted) ++transfer->invalidFiles;
        else if (file->type >= 2 && file->type <= 4) ++transfer->symlinks;
        else if (file->size > 0x7fffffffUL) ++transfer->tooLarge;
        else ++transfer->invalidFiles;
        CompleteEntry(job);
        return true;
    }
    if (file->type == BEP_REGULAR)
        return FilePrepared(job, storage_file_begin(&transfer->storage, file->name,
            (UInt32)file->size, transfer->entry.version));

    StorageResult result = storage_make_directory(&transfer->storage, file->name);
    if (result == storageOk || result == storageUnchanged) {
        CompleteEntry(job);
        return true;
    }
    if (result == storageConflict) ++transfer->conflicts;
    else if (result == storageUnsafePath) {
        ++transfer->skipped;
        ++transfer->unsafePaths;
    }
    else return FolderFail(job, storage_error_text(result), 0);
    CompleteEntry(job);
    return true;
}

static Boolean BeginFolder(SyncJob *job)
{
    FolderTransfer *transfer = &job->transfer;
    const SyncFolder *folder = &job->folders[job->active];
    const RemoteFolder *remote = &job->remote[job->active];
    if (!folder->binding)
        return FolderFail(job, "Choose this folder's SD card in Folders.", 0);
    if (!remote->offered)
        return FolderFail(job, remote->info.encrypted ?
            "Encrypted shares are unsupported." : "Folder is not shared with this Palm or is paused.", 0);
    StorageResult result = storage_open(&transfer->storage, folder->destination, folder->binding);
    if (result != storageOk) return FolderFail(job, storage_error_text(result), 0);
    FileRef spool;
    result = storage_spool_open(&transfer->storage, &spool);
    if (result != storageOk) return FolderFail(job, storage_error_text(result), 0);
    manifest_init(&transfer->manifest, spool);
    transfer->since = TimGetTicks();
    transfer->started = true;
    SetIndexed(job, remote->info.max_sequence == 0);
    if (!QueueCluster(job, folder->id)) return false;
    UInt16 capacity;
    UInt8 *out = TxSpace(job, &capacity);
    return Queue(job, bep_encode_empty_index(out, capacity, folder->id));
}

static Boolean BepStep(SyncJob *job)
{
    FolderTransfer *transfer = &job->transfer;
    if (job->txEnd) return WriteTls(job);
    if (job->presence) {
        /* An empty Cluster Config keeps presence separate from folder sync. */
        if (!job->configured && Expired(job->since, 45))
            return Fail(job, "Peer did not open a Syncthing session.", 0);
        if (Expired(job->lastRx, 180))
            return Fail(job, "Idle connection timed out.", 0);
        if (job->configured && Expired(job->lastTx, 30)) {
            UInt16 capacity;
            UInt8 *out = TxSpace(job, &capacity);
            return Queue(job, bep_encode_ping(out, capacity));
        }
        return ReadTls(job);
    }
    if (job->active == job->count) {
        UInt16 capacity;
        UInt8 *out = TxSpace(job, &capacity);
        if (!Queue(job, bep_encode_close(out, capacity, "Sync complete"))) return false;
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
        return Queue(job, bep_encode_ping(out, capacity));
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
    if (transfer->preparing)
        return FilePrepared(job, storage_file_prepare_step(&transfer->storage));
    if (transfer->downloading) {
        if (!transfer->readyToPublish) return RequestBlock(job);
#ifdef PALMSYNCTHING_BENCHMARK
        UInt32 started = TimGetTicks();
#endif
        StorageResult result = storage_file_finish(&transfer->storage);
#ifdef PALMSYNCTHING_BENCHMARK
        transfer->publishTicks += TimGetTicks() - started;
#endif
        if (result != storageOk) return FolderFail(job, storage_error_text(result), 0);
        transfer->readyToPublish = transfer->downloading = false;
        ++transfer->downloaded;
        StrCopy(transfer->lastDownloaded, transfer->entry.file.name);
        CompleteEntry(job);
        return true;
    }
    return NextFile(job);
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
    job->settings = settings;
    job->identity = identity;
    job->folders = folders;
    job->count = count;
    job->presence = count == 0;
    job->socket = -1;
    job->timeout = (Int32)SysTicksPerSecond() / 12;
    if (!job->timeout) job->timeout = 1;
    storage_init(&job->transfer.storage);

    *error = OpenForPairing(&job->tls);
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

static Boolean Connect(SyncJob *job)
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

        NetSocketAddrINType address = { netSocketAddrINET, job->settings->port,
                                        job->settings->address };
        if (NetLibSocketConnect(job->net, job->socket, (NetSocketAddrType *)&address,
                               sizeof(address), job->timeout, &error) < 0) {
            if (error != netErrWouldBlock && error != netErrAlreadyInProgress)
                return Fail(job, "Could not connect to the peer.", error);
            job->state = JOB_CONNECTING;
            return true;
        }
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
    Int16 disabled = 0;
    if (NetLibSocketOptionSet(job->net, job->socket, netSocketOptLevelSocket,
            netSocketOptSockNonBlocking, &disabled, sizeof(disabled), job->timeout, &error) < 0)
        return Fail(job, "Could not configure TLS socket.", error);
    job->since = TimGetTicks();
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
    storage_close(&job->transfer.storage);
    MemSet(&job->transfer, sizeof(job->transfer), 0);
    ++job->active;
}

void sync_stop(SyncJob *job)
{
    job->stop = true;
}

void sync_card_removed(SyncJob *job, UInt16 volume)
{
    FolderTransfer *transfer = &job->transfer;
    if (transfer->storage.volume != volume) return;
    storage_on_unmount(&transfer->storage, volume);
    transfer->removed = true;
    transfer->collecting = false;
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
    } else if (job->stop) {
        StrCopy(out, "Stopped.");
    } else if (transfer->error) {
        if (transfer->detail)
            StrPrintF(out, "%s (%d)", transfer->error, transfer->detail);
        else StrCopy(out, transfer->error);
    } else if (transfer->done || job->finish) {
        if (transfer->skipped || transfer->conflicts) {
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
        StrCopy(out, transfer->readyToPublish ? "Saving to SD..." : "Downloading...");
    } else {
        StrCopy(out, "Checking files...");
    }
}

Boolean sync_peer_connected(const SyncJob *job)
{
    return job->configured && !job->finish;
}

void sync_progress(const SyncJob *job, SyncProgress *progress)
{
    const FolderTransfer *transfer = &job->transfer;
    MemSet(progress, sizeof(*progress), 0);
    progress->peerName = job->peerName;
    progress->authenticated = sync_peer_connected(job);
    progress->hasTotal = transfer->indexed;
    progress->completed = transfer->done && !transfer->error && !job->error && !job->stop;
    progress->checked = transfer->processed;
    progress->total = transfer->entries;
    progress->lastDownloaded = transfer->lastDownloaded;
    if (!job->finish && !transfer->done && !transfer->error &&
        (transfer->preparing || transfer->downloading)) {
        progress->file = transfer->entry.file.name;
        progress->transferring = transfer->downloading;
        progress->fileSize = (UInt32)transfer->entry.file.size;
        progress->fileBytes = transfer->readyToPublish ? progress->fileSize :
            transfer->downloading ? (UInt32)transfer->block.offset + transfer->blockReceived : 0;
    }
}

Boolean sync_report(const SyncJob *job, Char *out)
{
    const FolderTransfer *transfer = &job->transfer;
    if (!transfer->skipped && !transfer->conflicts) return false;
    StrPrintF(out,
        "Conflicts: %lu (case: %lu)\n"
        "Symlinks: %lu\nUnsupported paths: %lu\nFiles too large: %lu\n"
        "Invalid entries: %lu\nFiles unavailable on peer: %lu",
        transfer->conflicts, transfer->caseCollisions, transfer->symlinks, transfer->unsafePaths,
        transfer->tooLarge, transfer->invalidFiles, transfer->changedRemote);
    return true;
}

Int32 sync_event_timeout(const SyncJob *job)
{
    if (!job) return evtWaitForever;
    if (job->presence && job->configured && job->waitingForTls)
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
    Char record[480];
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
    StrPrintF(record + at, ",%lu,%lu,%lu,%lu,%lu,%lu\n", transfer->downloadReadCalls,
        profile.postHandshake.ticks[palmTlsHsNetwork] - job->beforeFolder.postHandshake.ticks[palmTlsHsNetwork],
        profile.postHandshake.calls[palmTlsHsNetwork] - job->beforeFolder.postHandshake.calls[palmTlsHsNetwork],
        profile.postHandshake.ticks[palmTlsHsRecord] - job->beforeFolder.postHandshake.ticks[palmTlsHsRecord],
        profile.postHandshake.calls[palmTlsHsRecord] - job->beforeFolder.postHandshake.calls[palmTlsHsRecord],
        profile.postHandshake.ticks[palmTlsHsOther] - job->beforeFolder.postHandshake.ticks[palmTlsHsOther]);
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

void sync_free(SyncJob *job)
{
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
    if (job->netOpen) NetLibClose(job->net, false);
    if (job->netLoaded) SysLibRemove(job->net);
    sync_close_random(&job->tls);
    storage_close(&job->transfer.storage);
    if (job->recordRx) MemPtrFree(job->recordRx);
    MemPtrFree(job);
}
