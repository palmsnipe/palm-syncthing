#ifndef PALMSYNCTHING_RETENTION_H
#define PALMSYNCTHING_RETENTION_H

#include <stdint.h>

typedef enum {
    VERSIONING_OFF,
    VERSIONING_TRASH,
    VERSIONING_SIMPLE,
    VERSIONING_STAGGERED
} VersioningMode;

/* Versions arrive in ascending archive time. Track the last one kept. */
typedef struct {
    uint32_t now, newest, last_kept;
    uint16_t count, keep;
    VersioningMode mode;
} Retention;

/* For Trash and Simple, count is the number of versions still to visit. */
int retention_keep(Retention *policy, uint32_t timestamp);

#endif
