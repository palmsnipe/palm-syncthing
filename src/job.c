#include "job.h"
#include "bep.h"
#include "manifest.h"
#include "resource.h"
#include <NetMgr.h>

#define RX_SIZE 4096
#define RX_RECORD_SIZE 16384
#define RX_HEAP_RESERVE (64UL * 1024)
#define TX_SIZE 2048
#define DEFAULT_PORT 22000
#define PALM_UNIX_EPOCH 2082844800UL

typedef enum {
    JOB_CONNECT, JOB_CONNECTING, JOB_TLS, JOB_HANDSHAKE, JOB_BEP, JOB_CLOSING
} JobState;

typedef struct {
    UInt16 ref;
    Boolean loaded;
    Boolean open;
} TlsLibrary;

struct SyncJob {
    const SyncSettings *settings;
    const SyncIdentity *identity;
    TlsLibrary tls;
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
    Boolean stop, removed;

    PalmStorage storage;
    Manifest manifest;
    BepParser parser;
    BepCluster cluster;
    Boolean configured, indexed, gotIndex, collecting, needIndex;
    uint64_t lastSequence, batchSequence;
    ManifestEntry entry;
    BepBlock block;
    Sha256 blockHash;
    UInt32 blockNumber, blockReceived, request, requestId;
    Boolean preparing, downloading, readyToPublish, finish;
    Boolean waitingForTls; /* Last BEP step could not make I/O progress. */
    UInt32 entries, processed;
    Char peerName[BEP_DEVICE_NAME_MAX + 1];
    Char lastDownloaded[BEP_PATH_MAX + 1];
    UInt32 downloaded, unchanged, skipped, conflicts;
    UInt32 unsafePaths, caseCollisions, symlinks, tooLarge, invalidFiles, changedRemote;
#ifdef PALMSYNCTHING_BENCHMARK
    UInt32 started, tlsStarted, tlsDone, indexDone, blocks, checkEventTicks;
    UInt32 downloadEventTicks, downloadReadTicks, publishTicks;
    UInt32 fileReadyEventTicks, fileBlockedEventTicks, fileTlsStalls;
    UInt32 downloadReadCalls;
    uint64_t bytes;
#endif
    UInt16 txAt, txEnd;
    UInt8 tx[TX_SIZE];
    UInt8 rx[RX_SIZE];
    UInt8 *recordRx;
    Boolean triedRecordRx;
};

static Boolean ReadNumber(const Char **cursor, UInt32 max, UInt32 *value)
{
    const Char *p = *cursor;
    UInt32 number = 0;
    if (*p < '0' || *p > '9') return false;
    do {
        number = number * 10 + (UInt32)(*p++ - '0');
        if (number > max) return false;
    } while (*p >= '0' && *p <= '9');
    *cursor = p;
    *value = number;
    return true;
}

Boolean sync_parse_address(const Char *input, UInt32 *address, UInt16 *port)
{
    UInt32 result = 0, n;
    for (UInt16 i = 0; i < 4; ++i) {
        if (i && *input++ != '.') return false;
        if (!ReadNumber(&input, 255, &n)) return false;
        result = (result << 8) | n;
    }
    n = DEFAULT_PORT;
    if (*input == ':') {
        ++input;
        if (!ReadNumber(&input, 65535, &n)) return false;
    }
    if (*input || !n || !result || result >= 0xe0000000UL) return false;
    *address = result;
    *port = (UInt16)n;
    return true;
}

static void TlsClose(TlsLibrary *tls)
{
    if (tls->open) PalmTlsLibClose(tls->ref);
    if (tls->loaded) SysLibRemove(tls->ref);
    MemSet(tls, sizeof(*tls), 0);
}

static const Char *TlsOpen(TlsLibrary *tls)
{
    Err error = SysLibFind(PALM_TLS_LIB_NAME, &tls->ref);
    if (error != errNone) {
        error = SysLibLoad(sysFileTLibrary, PALM_TLS_LIB_CREATOR, &tls->ref);
        if (error != errNone) return "Install the PalmTLS ARM PRC.";
        tls->loaded = true;
    }
    if (PalmTlsLibOpen(tls->ref) != errNone) {
        TlsClose(tls);
        return "PalmTLS could not open.";
    }
    tls->open = true;
    UInt32 caps = 0;
    if (PalmTlsLibGetCapabilities(tls->ref, &caps) != errNone ||
        (caps & (PALM_TLS_CAP_PINNED_CLIENT | PALM_TLS_CAP_COOPERATIVE_IO)) !=
        (PALM_TLS_CAP_PINNED_CLIENT | PALM_TLS_CAP_COOPERATIVE_IO)) {
        TlsClose(tls);
        return "Install a PalmTLS build with pinned client support.";
    }
    UInt32 randomCaps = PALM_TLS_CAP_QUALIFIED_RANDOM;
#ifdef PALMSYNCTHING_EMULATOR_TEST
    randomCaps |= PALM_TLS_CAP_TEST_RANDOM;
#endif
    if (!(caps & randomCaps)) {
        TlsClose(tls);
        return "No verified random provider for this Palm.";
    }
    return NULL;
}

const Char *sync_generate_identity(SyncIdentity *identity)
{
    TlsLibrary tls = {0};
    const Char *error = TlsOpen(&tls);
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
    TlsClose(&tls);
    if (call != errNone || result.status != palmTlsStatusOk ||
        !result.certificateLength || result.certificateLength > sizeof(identity->certificate) ||
        !result.privateKeyLength || result.privateKeyLength > sizeof(identity->privateKey)) {
        MemSet(identity, sizeof(*identity), 0);
        return result.status == palmTlsStatusRandomUnavailable ?
            "No verified random provider for this Palm." : "Could not generate Palm identity.";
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

static Boolean StorageOk(SyncJob *job, StorageResult result)
{
    return result == storageOk || Fail(job, storage_error_text(result), 0);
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
    UInt16 capacity;
    UInt8 *out = TxSpace(job, &capacity);
    return Queue(job, bep_encode_cluster(out, capacity, job->settings->folder,
        job->identity->fingerprint, job->settings->peer));
}

static int IndexWriteFailed(SyncJob *job)
{
    Err error = job->manifest.error;
    Fail(job, error == vfsErrVolumeFull ? "SD card is full." :
        "Could not write the SD index.", (Int16)error);
    return 1;
}

static void CompleteEntry(SyncJob *job)
{
    ++job->processed;
}

static void SetIndexed(SyncJob *job, Boolean indexed)
{
    job->indexed = indexed;
#ifdef PALMSYNCTHING_BENCHMARK
    if (indexed) job->indexDone = TimGetTicks();
#endif
}

static Boolean RequestBlock(SyncJob *job)
{
    if (!manifest_block(&job->manifest, job->blockNumber, &job->block))
        return Fail(job, "Could not read SD index.", 0);

    sha256_init(&job->blockHash);
    job->blockReceived = 0;
    if (!job->block.size) {
        UInt8 digest[32];
        sha256_final(&job->blockHash, digest);
        if (job->entry.file.size || job->entry.blocks != 1 ||
            MemCmp(digest, job->block.hash, sizeof(digest)) != 0)
            return Fail(job, "Empty file block has an invalid hash.", 0);
        job->readyToPublish = true;
        return true;
    }

    UInt16 capacity;
    UInt8 *out = TxSpace(job, &capacity);
    if (++job->requestId > 0x7fffffffUL) job->requestId = 1;
    if (!Queue(job, bep_encode_request(out, capacity, job->requestId,
            job->settings->folder, job->entry.file.name, job->blockNumber, &job->block)))
        return false;
    job->request = job->requestId;
    job->responseSince = TimGetTicks();
    return true;
}

static int Receive(void *context, BepEvent event, const void *data, uint16_t length)
{
    SyncJob *job = context;
    UInt16 capacity;
    UInt8 *out;
    switch (event) {
    case BEP_HELLO:
        StrCopy(job->peerName, ((const BepHello *)data)->name);
        return QueueCluster(job) ? 0 : 1;
    case BEP_CLUSTER: {
        const BepCluster *cluster = data;
        if (!cluster->found || !cluster->has_local || !cluster->has_peer ||
            cluster->secondary || cluster->paused || cluster->encrypted) {
            Fail(job, cluster->encrypted ? "Encrypted shares are unsupported." :
                "Folder is not shared with this Palm or is paused.", 0);
            return 1;
        }
        if (job->configured && (job->cluster.index_id != cluster->index_id ||
                               job->cluster.max_sequence != cluster->max_sequence)) {
            Fail(job, "Share changed. Run sync again.", 0);
            return 1;
        }
        if (!job->configured) {
            job->cluster = *cluster;
            job->configured = true;
            job->needIndex = true;
            SetIndexed(job, cluster->max_sequence == 0);
            job->since = TimGetTicks();
        }
        return 0;
    }
    case BEP_INDEX_BEGIN:
        if (!job->configured) break;
        job->collecting = !job->indexed;
        job->batchSequence = 0;
        return 0;
    case BEP_FILE_BEGIN: {
        const BepIndex *index = data;
        /* The peer can still be sending an index for another configured share.
         * Ignore it before writing file records when the folder is known. */
        if (!job->batchSequence && index->folder_valid &&
            StrCompare(index->folder, job->settings->folder) != 0)
            job->collecting = false;
        if (!job->collecting || manifest_begin_file(&job->manifest)) return 0;
        return IndexWriteFailed(job);
    }
    case BEP_BLOCK:
        if (!job->collecting || manifest_add_block(&job->manifest, data)) return 0;
        return IndexWriteFailed(job);
    case BEP_FILE_END: {
        if (!job->collecting) return 0;
        const BepFile *file = data;
        if (file->sequence <= job->batchSequence || file->sequence <= job->lastSequence)
            break;
        job->batchSequence = file->sequence;
        if (manifest_end_file(&job->manifest, file)) {
            ++job->entries;
            return 0;
        }
        return IndexWriteFailed(job);
    }
    case BEP_INDEX_END: {
        const BepIndex *index = data;
        if (!index->folder_valid) break;
        if (StrCompare(index->folder, job->settings->folder) != 0) {
            if (job->batchSequence) break;
            return 0;
        }
        if (!job->collecting) return 0;
        job->collecting = false;
        if (job->gotIndex != (index->update != 0) ||
            (index->update && index->prev_sequence != job->lastSequence) ||
            index->last_sequence != job->batchSequence)
            break;
        job->gotIndex = true;
        job->lastSequence = index->last_sequence;
        SetIndexed(job, job->lastSequence >= job->cluster.max_sequence);
        return 0;
    }
    case BEP_RESPONSE_BEGIN:
        if (!job->request) break;
        return 0;
    case BEP_RESPONSE_DATA: {
        if (!job->request || length > job->block.size - job->blockReceived) break;
        /* The file digest starts at the first block, so one hash is enough
         * until the next block starts with a fresh state. */
        Sha256 *blockHash = job->blockNumber ? &job->blockHash : NULL;
        if (!StorageOk(job, storage_file_write(&job->storage, data, length,
                                               blockHash))) return 1;
        job->blockReceived += length;
        return 0;
    }
    case BEP_RESPONSE_END: {
        const BepResponse *response = data;
        if (!job->request || response->id != job->request) break;
        job->request = 0;
        if (response->code != BEP_RESPONSE_OK) {
            storage_file_abort(&job->storage);
            ++job->skipped;
            ++job->changedRemote;
            job->downloading = false;
            CompleteEntry(job);
            return 0;
        }
        if (response->data_size != job->block.size || job->blockReceived != job->block.size)
            break;
        UInt8 digest[32];
        if (job->blockNumber)
            sha256_final(&job->blockHash, digest);
        else
            storage_file_prefix_digest(&job->storage, digest);
        if (MemCmp(digest, job->block.hash, sizeof(digest)) != 0) {
            Fail(job, "Block hash mismatch. File was not installed.", 0);
            return 1;
        }
        ++job->blockNumber;
#ifdef PALMSYNCTHING_BENCHMARK
        ++job->blocks;
        job->bytes += job->blockReceived;
#endif
        job->readyToPublish = job->blockNumber == job->entry.blocks;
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
    bep_parser_init(&job->parser, job->settings->folder, job->identity->fingerprint,
                    job->settings->peer, Receive, job);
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
        return Fail(job, "No verified random provider for this Palm.", 0);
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
        job->downloadReadTicks += TimGetTicks() - started;
        ++job->downloadReadCalls;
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
        return Fail(job, "Peer disconnected before sync completed.", 0);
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
    job->preparing = result == storageChecking;
    if (job->preparing) return true;
    if (result == storageOk) {
        job->downloading = true;
        job->blockNumber = 0;
        return RequestBlock(job);
    }
    if (result == storageUnchanged) ++job->unchanged;
    else if (result == storageConflict) ++job->conflicts;
    else if (result == storageUnsafePath) {
        ++job->skipped;
        ++job->unsafePaths;
    }
    else return StorageOk(job, result);
    CompleteEntry(job);
    return true;
}

static Boolean NextFile(SyncJob *job)
{
    ManifestResult next = manifest_next(&job->manifest, &job->entry);
    switch (next) {
    case manifestDone: {
        UInt16 capacity;
        UInt8 *out = TxSpace(job, &capacity);
        if (!Queue(job, bep_encode_close(out, capacity, "Sync complete"))) return false;
        job->state = JOB_CLOSING;
        job->since = TimGetTicks();
        return true;
    }
    case manifestIo:
        return Fail(job, "Could not read SD index.", 0);
    case manifestSkip:
        CompleteEntry(job);
        return true;
    case manifestCollision:
        ++job->conflicts;
        ++job->caseCollisions;
        CompleteEntry(job);
        return true;
    case manifestFile:
        break;
    }

    const BepFile *file = &job->entry.file;
    if (file->deleted) {
        CompleteEntry(job);
        return true;
    }
    if (!job->entry.usable || file->encrypted ||
        file->invalid || (file->type != BEP_REGULAR && file->type != BEP_DIRECTORY)) {
        ++job->skipped;
        if (!file->name_valid || !storage_path_valid(file->name)) ++job->unsafePaths;
        else if (file->invalid || file->encrypted) ++job->invalidFiles;
        else if (file->type >= 2 && file->type <= 4) ++job->symlinks;
        else if (file->size > 0x7fffffffUL) ++job->tooLarge;
        else ++job->invalidFiles;
        CompleteEntry(job);
        return true;
    }
    if (file->type == BEP_REGULAR)
        return FilePrepared(job, storage_file_begin(&job->storage, file->name,
            (UInt32)file->size, job->entry.version));

    StorageResult result = storage_make_directory(&job->storage, file->name);
    if (result == storageOk || result == storageUnchanged) {
        CompleteEntry(job);
        return true;
    }
    if (result == storageConflict) ++job->conflicts;
    else if (result == storageUnsafePath) {
        ++job->skipped;
        ++job->unsafePaths;
    }
    else return StorageOk(job, result);
    CompleteEntry(job);
    return true;
}

static Boolean BepStep(SyncJob *job)
{
    if (job->txEnd) return WriteTls(job);
    if (job->configured && !job->needIndex && Expired(job->lastTx, 30)) {
        UInt16 capacity;
        UInt8 *out = TxSpace(job, &capacity);
        return Queue(job, bep_encode_ping(out, capacity));
    }
    if (!job->indexed || job->request || !job->configured) {
        if (!job->configured && Expired(job->since, 45))
            return Fail(job, "No shared folder configuration received.", 0);
        if (job->configured && !job->indexed &&
            (Expired(job->lastRx, 30) || Expired(job->since, 180)))
            return Fail(job, "The initial index did not finish.", 0);
        if (job->request && Expired(job->responseSince, 180))
            return Fail(job, "Timed out reading a file block.", 0);
        if (!job->needIndex) return ReadTls(job);
    }
    if (job->needIndex) {
        UInt16 capacity;
        UInt8 *out = TxSpace(job, &capacity);
        job->needIndex = false;
        return Queue(job, bep_encode_empty_index(out, capacity, job->settings->folder));
    }
    if (job->preparing)
        return FilePrepared(job, storage_file_prepare_step(&job->storage));
    if (job->downloading) {
        if (!job->readyToPublish) return RequestBlock(job);
#ifdef PALMSYNCTHING_BENCHMARK
        UInt32 started = TimGetTicks();
#endif
        StorageResult result = storage_file_finish(&job->storage);
#ifdef PALMSYNCTHING_BENCHMARK
        job->publishTicks += TimGetTicks() - started;
#endif
        if (!StorageOk(job, result)) return false;
        job->readyToPublish = job->downloading = false;
        ++job->downloaded;
        StrCopy(job->lastDownloaded, job->entry.file.name);
        CompleteEntry(job);
        return true;
    }
    return NextFile(job);
}

SyncJob *sync_start(const SyncSettings *settings, const SyncIdentity *identity,
                    const Char **error)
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
    job->socket = -1;
    job->timeout = (Int32)SysTicksPerSecond() / 12;
    if (!job->timeout) job->timeout = 1;
    storage_init(&job->storage);

    *error = TlsOpen(&job->tls);
    if (*error) goto fail;
    StorageResult result = storage_open(&job->storage, settings->destination, &settings->binding);
    if (result != storageOk) {
        *error = storage_error_text(result);
        goto fail;
    }
    FileRef spool;
    result = storage_spool_open(&job->storage, &spool);
    if (result != storageOk) {
        *error = storage_error_text(result);
        goto fail;
    }
    manifest_init(&job->manifest, spool);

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
    if (job->stop || job->removed) {
        if (job->removed) Fail(job, "SD card removed.", 0);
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
        if (job->indexed && job->waitingForTls) ++job->fileTlsStalls;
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

void sync_stop(SyncJob *job)
{
    job->stop = true;
}

void sync_card_removed(SyncJob *job, UInt16 volume)
{
    if (job->storage.volume != volume) return;
    storage_on_unmount(&job->storage, volume);
    job->removed = true;
}

void sync_status(const SyncJob *job, Char *out)
{
    if (job->error) {
        if (job->tlsStatus)
            StrPrintF(out, "%s (%u/%d)", job->error, job->tlsStatus, job->detail);
        else if (job->detail)
            StrPrintF(out, "%s (%d)", job->error, job->detail);
        else
            StrCopy(out, job->error);
    } else if (job->stop) {
        StrCopy(out, "Stopped.");
    } else if (job->finish) {
        if (job->skipped || job->conflicts) {
            StrPrintF(out, "%lu downloaded, %lu unchanged\n%lu skipped, %lu conflicts",
                job->downloaded, job->unchanged, job->skipped, job->conflicts);
        } else {
            StrPrintF(out, "Sync complete.\n%lu downloaded, %lu unchanged",
                job->downloaded, job->unchanged);
        }
    } else if (job->state <= JOB_CONNECTING) {
        StrCopy(out, "Connecting...");
    } else if (job->state <= JOB_HANDSHAKE) {
        StrCopy(out, "Verifying peer...");
    } else if (!job->configured) {
        StrCopy(out, "Opening shared folder...");
    } else if (!job->indexed) {
        StrCopy(out, "Reading shared folder index...");
    } else if (job->downloading) {
        StrCopy(out, job->readyToPublish ? "Saving to SD..." : "Downloading...");
    } else {
        StrCopy(out, "Checking files...");
    }
}

void sync_progress(const SyncJob *job, SyncProgress *progress)
{
    MemSet(progress, sizeof(*progress), 0);
    progress->peerName = job->peerName;
    progress->authenticated = job->state >= JOB_BEP && !job->finish;
    progress->hasTotal = job->indexed;
    progress->completed = job->finish && !job->error && !job->stop;
    progress->checked = job->processed;
    progress->total = job->entries;
    progress->lastDownloaded = job->lastDownloaded;
    if (!job->finish && (job->preparing || job->downloading)) {
        progress->file = job->entry.file.name;
        progress->transferring = job->downloading;
        progress->fileSize = (UInt32)job->entry.file.size;
        progress->fileBytes = job->readyToPublish ? progress->fileSize :
            job->downloading ? (UInt32)job->block.offset + job->blockReceived : 0;
    }
}

Boolean sync_report(const SyncJob *job, Char *out)
{
    if (!job->skipped && !job->conflicts) return false;
    StrPrintF(out,
        "Conflicts: %lu (case: %lu)\n"
        "Symlinks: %lu\nUnsupported paths: %lu\nFiles too large: %lu\n"
        "Invalid entries: %lu\nFiles unavailable on peer: %lu",
        job->conflicts, job->caseCollisions, job->symlinks, job->unsafePaths,
        job->tooLarge, job->invalidFiles, job->changedRemote);
    return true;
}

Int32 sync_event_timeout(const SyncJob *job)
{
    if (!job) return evtWaitForever;
    /* After the index, poll UI events without sleeping while file work can
     * advance. A TLS stall restores the one-tick backoff until progress. */
    return job->indexed && !job->waitingForTls ? 0 : 1;
}

#ifdef PALMSYNCTHING_BENCHMARK
void sync_benchmark_event_wait(SyncJob *job, UInt32 ticks)
{
    if (job->preparing) job->checkEventTicks += ticks;
    else if (job->downloading) job->downloadEventTicks += ticks;
    if (job->indexed) {
        if (job->waitingForTls) job->fileBlockedEventTicks += ticks;
        else job->fileReadyEventTicks += ticks;
    }
}

void sync_benchmark_save(const SyncJob *job)
{
    if (!job->finish || job->error || job->stop || job->skipped || job->conflicts) return;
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
        job->tlsDone - job->tlsStarted, job->indexDone - job->tlsDone,
        finished - job->indexDone, finished - job->started,
        job->downloaded, job->unchanged, job->blocks, (UInt32)job->bytes,
        job->storage.readTicks, job->storage.hashTicks, job->checkEventTicks,
        job->storage.readCalls, job->downloadReadTicks, job->storage.writeTicks,
        job->storage.writeHashTicks, job->downloadEventTicks,
        job->publishTicks, job->fileReadyEventTicks, job->fileBlockedEventTicks,
        job->fileTlsStalls);
    UInt16 at = StrLen(record);
    for (UInt16 i = 0; i < palmTlsHsPhaseCount; ++i)
        at += StrPrintF(record + at, ",%lu", profile.handshake.ticks[i]);
    StrPrintF(record + at, ",%lu,%lu,%lu,%lu,%lu,%lu\n", job->downloadReadCalls,
        profile.postHandshake.ticks[palmTlsHsNetwork],
        profile.postHandshake.calls[palmTlsHsNetwork],
        profile.postHandshake.ticks[palmTlsHsRecord],
        profile.postHandshake.calls[palmTlsHsRecord],
        profile.postHandshake.ticks[palmTlsHsOther]);
    Char path[STORAGE_ROOT_MAX + sizeof("/PSYNC.BEN")];
    StrPrintF(path, "%s/PSYNC.BEN", job->storage.root);
    FileRef file;
    UInt32 written;
    if (job->bytes <= UINT32_MAX && VFSFileOpen(job->storage.volume, path,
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
    TlsClose(&job->tls);
    storage_close(&job->storage);
    if (job->recordRx) MemPtrFree(job->recordRx);
    MemPtrFree(job);
}
