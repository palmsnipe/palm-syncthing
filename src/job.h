#ifndef PALMSYNCTHING_JOB_H
#define PALMSYNCTHING_JOB_H

#include <PalmOS.h>
#define PALMOS 1
#include <palm_tls.h>
#include "bep.h"
#include "storage.h"
#include "segments.h"
#include "sync_activity.h"

#define SYNC_FOLDER_MAX 64
#define SYNC_MAX_FOLDERS 8
#define SYNC_REPORT_SIZE 448
#define SYNC_MAX_OFFERS 16
#define SYNC_DEVICE_NAME_MAX 63

typedef enum {
    SYNC_RECEIVE_ONLY,
    SYNC_PREVIEW,
    SYNC_SEND_RECEIVE
} SyncDirection;

typedef struct {
    UInt32 certificateLength, privateKeyLength;
    UInt8 certificate[PALM_TLS_IDENTITY_CERT_MAX];
    UInt8 privateKey[PALM_TLS_IDENTITY_KEY_MAX];
    UInt8 fingerprint[32];
} SyncIdentity;

typedef struct {
    CodeSegments code;
    UInt32 address; /* IPv4 network-order value on the big-endian Palm. */
    UInt16 port;
    UInt8 peer[32];
    const Char *deviceName;
    Boolean qualifiedRandomOnly;
} SyncSettings;

typedef struct {
    const Char *id;
    Char *label; /* Writable display label, BEP_FOLDER_LABEL_MAX + 1 bytes. */
    const Char *destination;
    const StorageBinding *binding;
    VersioningMode versioning;
    SyncDirection direction;
} SyncFolder;

typedef struct SyncJob SyncJob;

typedef struct {
    Char id[SYNC_FOLDER_MAX + 1];
    Char label[BEP_FOLDER_LABEL_MAX + 1];
} SyncFolderOffer;

typedef struct {
    const Char *peerName;
    const Char *file;
    const Char *lastDownloaded;
    UInt32 checked, total, scannedFiles;
    UInt32 fileBytes, fileSize;
    Boolean authenticated, labelsChanged, hasTotal, scanning, transferring, completed, partial;
} SyncProgress;

typedef struct {
    UInt16 ref;
    Boolean loaded, open;
} SyncRandom;

extern const Char syncRandomNeeded[];
const Char *sync_seed_random(SyncRandom *tls, const PalmTlsStylusSample *samples,
                            UInt16 count);
void sync_close_random(SyncRandom *tls);

const Char *sync_generate_identity(SyncIdentity *identity);
/* Settings, identity, and folder profiles are borrowed until sync_free. */
SyncJob *sync_start(const SyncSettings *settings, const SyncIdentity *identity,
                    const SyncFolder *folders, UInt16 count, const Char **error);
SyncJob *sync_presence_start(const SyncSettings *settings, const SyncIdentity *identity,
                             const Char **error);
/* The caller owns the SYNC_MAX_OFFERS entries until sync_free. */
SyncJob *sync_browse_start(const SyncSettings *settings, const SyncIdentity *identity,
                           SyncFolderOffer *offers, const Char **error);
void sync_keep_open(SyncJob *job, UInt16 generation);
void sync_enable_index(SyncJob *job, UInt16 generation);
Boolean sync_step(SyncJob *job);
Int16 sync_live_folder(const SyncJob *job, UInt16 scan);
Boolean sync_live_ready(const SyncJob *job, UInt16 folder);
void sync_live_run(SyncJob *job, UInt16 folder, Boolean scan, Boolean full);
void sync_live_idle(SyncJob *job);
Boolean sync_peer_connected(const SyncJob *job);
UInt16 sync_offer_count(const SyncJob *job);
/* While running, report a finished folder before advancing to the next one. */
Boolean sync_folder_finished(const SyncJob *job);
void sync_next_folder(SyncJob *job);
/* Poll input without sleeping while file processing can make progress. */
Int32 sync_event_timeout(const SyncJob *job);
void sync_stop(SyncJob *job);
void sync_card_removed(SyncJob *job, UInt16 volume);
void sync_status(const SyncJob *job, Char *out);
void sync_progress(const SyncJob *job, SyncProgress *progress);
SyncPhase sync_phase(const SyncJob *job);
Boolean sync_report(const SyncJob *job, Char *out);
#ifdef PALMSYNCTHING_BENCHMARK
void sync_benchmark_event_wait(SyncJob *job, UInt32 ticks);
#endif
void sync_free(SyncJob *job);
void sync_free_scheduled(SyncJob *job);

#endif
