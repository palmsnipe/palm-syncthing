#ifndef PALMSYNCTHING_SEGMENTS_H
#define PALMSYNCTHING_SEGMENTS_H

#include <PalmOS.h>

/* PilotMain owns both locks. Jobs borrow these bases until shutdown. */
typedef struct {
    const UInt8 *bep;
    const UInt8 *storage;
} CodeSegments;

/* Each list also emits the four-byte bra.w instructions in segment_vectors.S. */
enum {
#define VECTOR(name) BEP_SLOT_##name,
#include "bep_vectors.inc"
#undef VECTOR
};
enum {
#define VECTOR(name) SD_SLOT_##name,
#include "storage_vectors.inc"
#undef VECTOR
};

#define BEP_CALL_AT(base, name) ((__typeof__(&name))((base) + 4 * BEP_SLOT_##name))
#define BEP_CALL(ctx, name) BEP_CALL_AT((ctx)->code.bep, name)
#define SD_CALL(ctx, name) ((__typeof__(&name))((ctx)->code.storage + 4 * SD_SLOT_##name))

#endif
