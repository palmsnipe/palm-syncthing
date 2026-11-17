#ifndef PALMSYNCTHING_SYNC_ACTIVITY_H
#define PALMSYNCTHING_SYNC_ACTIVITY_H

#include <PalmOS.h>

#define SYNC_HISTORY_LIMIT 20

typedef enum {
    syncPhaseConnect, syncPhaseIndex, syncPhaseCheck, syncPhaseTransfer, syncPhaseCount
} SyncPhase;

typedef enum {
    syncResultComplete, syncResultPartial, syncResultFailed, syncResultStopped
} SyncResult;

typedef struct {
    UInt32 started;
    UInt32 ticks[syncPhaseCount];
    UInt16 ticksPerSecond;
    UInt8 result;
    Boolean scheduled;
} SyncHistoryEntry;

typedef struct {
    UInt16 count;
    SyncHistoryEntry entries[SYNC_HISTORY_LIMIT];
} SyncHistory;

typedef struct {
    UInt32 next;
    UInt16 minutes;
    Boolean enabled, pending;
    Boolean qualifiedRandomOnly;
} SyncSchedule;

#endif
