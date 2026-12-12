#ifndef PALM_SYNCTHING_MANIFEST_FORMAT_H
#define PALM_SYNCTHING_MANIFEST_FORMAT_H

#include "manifest.h"
#include <stddef.h>

/* Offsets stay within the signed VFS seek range. A checkpoint excludes
 * bytes appended by an interrupted run. */
#define START_OFFSET ((UInt32)(2 * sizeof(ManifestCheckpoint)))
#define MAX_OFFSET 0x7fffffffUL

typedef struct {
    UInt32 format, end;
    uint64_t indexId, sequence;
    UInt32 checksum;
} ManifestCheckpoint;

_Static_assert((sizeof(ManifestCheckpoint) | sizeof(ManifestEntry) | sizeof(BepBlock)) % 2 == 0,
               "Manifest offsets must be word-aligned");

static inline Boolean SeekAt(FileRef file, UInt32 offset)
{
    if (offset > MAX_OFFSET) return false;
    Err result = VFSFileSeek(file, vfsOriginBeginning, (Int32)offset);
    if (result == errNone) return true;
    UInt32 actual;
    return result == vfsErrFileEOF && VFSFileTell(file, &actual) == errNone && actual == offset;
}

static inline Boolean ReadAt(FileRef file, UInt32 offset, void *data, UInt32 length)
{
    UInt32 actual = 0;
    if (!SeekAt(file, offset)) return false;
    Err error = VFSFileRead(file, length, data, &actual);
    return (error == errNone || error == vfsErrFileEOF) && actual == length;
}

static inline UInt8 Fold(UInt8 value)
{
    return value >= 'A' && value <= 'Z' ? value + 'a' - 'A' : value;
}

static inline UInt32 PathHash(const Char *name)
{
    UInt32 hash = 2166136261UL;
    while (*name) {
        hash ^= Fold((UInt8)*name++);
        hash *= 16777619UL;
    }
    return hash;
}

static inline Boolean ValidEntry(const ManifestEntry *entry)
{
    return entry->checksum == Crc16CalcBlock(entry, offsetof(ManifestEntry, checksum), 0) &&
        !entry->file.name[BEP_PATH_MAX];
}

static inline Boolean ReadEntry(FileRef file, UInt32 offset, ManifestEntry *entry)
{
    return ReadAt(file, offset, entry, sizeof(*entry)) && ValidEntry(entry);
}

static inline UInt32 HeaderChecksum(const ManifestCheckpoint *checkpoint)
{
    return Crc16CalcBlock(checkpoint, sizeof(*checkpoint) - sizeof(checkpoint->checksum), 0);
}

#endif
