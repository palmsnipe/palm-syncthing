#ifndef PALMSYNCTHING_JOB_H
#define PALMSYNCTHING_JOB_H

#include <PalmOS.h>
#define PALMOS 1
#include <palm_tls.h>
#include "storage.h"

#define SYNC_FOLDER_MAX 64

typedef struct {
    UInt32 certificateLength, privateKeyLength;
    UInt8 certificate[PALM_TLS_IDENTITY_CERT_MAX];
    UInt8 privateKey[PALM_TLS_IDENTITY_KEY_MAX];
    UInt8 fingerprint[32];
} SyncIdentity;

typedef struct {
    UInt32 address; /* IPv4 network-order value on the big-endian Palm. */
    UInt16 port;
    Char folder[SYNC_FOLDER_MAX + 1];
    UInt8 peer[32];
    StorageBinding binding;
    Char destination[STORAGE_DEST_MAX + 1];
} SyncSettings;

typedef struct SyncJob SyncJob;

typedef struct {
    const Char *peerName;
    const Char *file;
    const Char *lastDownloaded;
    UInt32 checked, total;
    UInt32 fileBytes, fileSize;
    Boolean authenticated, hasTotal, transferring, completed;
} SyncProgress;

Boolean sync_parse_address(const Char *input, UInt32 *address, UInt16 *port);
const Char *sync_generate_identity(SyncIdentity *identity);
SyncJob *sync_start(const SyncSettings *settings, const SyncIdentity *identity,
                    const Char **error);
Boolean sync_step(SyncJob *job);
/* Poll input without sleeping while file processing can make progress. */
Int32 sync_event_timeout(const SyncJob *job);
void sync_stop(SyncJob *job);
void sync_card_removed(SyncJob *job, UInt16 volume);
void sync_status(const SyncJob *job, Char *out);
void sync_progress(const SyncJob *job, SyncProgress *progress);
Boolean sync_report(const SyncJob *job, Char *out);
#ifdef PALMSYNCTHING_BENCHMARK
void sync_benchmark_event_wait(SyncJob *job, UInt32 ticks);
void sync_benchmark_save(const SyncJob *job);
#endif
void sync_free(SyncJob *job);

#endif
