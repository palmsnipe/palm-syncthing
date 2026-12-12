#include "manifest_compact.h"
#include "manifest_format.h"

#ifndef COMPACT_CALL
#define COMPACT_CALL(ctx, name) SD_CALL(ctx, name)
#endif

/* One-based positions in sequence order. Each hash chain contains only the
 * most recent revision of each exact spelling. Keep one preceding revision
 * as a potential block source. Missing older block lists use SD verification. */
typedef struct {
    UInt32 offset;
    UInt16 tag, next, previous, checksum;
} Revision;

#define DROPPED_REVISION 0xffffU

static UInt32 PlanCompaction(const Manifest *source, UInt16 entries, uint64_t sequence,
                             Revision *records)
{
    UInt16 heads[256];
    MemSet(heads, sizeof(heads), 0);
    UInt32 at = START_OFFSET, removed = 0;
    UInt16 dropped = 0;
    /* Bound both in-memory probes and SD reads under heavy tag collisions.
     * Hitting either budget just leaves the append log in place. */
    UInt16 probes = 16U * entries, reads = 2U * entries;
    uint64_t last = 0;
    for (UInt16 i = 1; i <= entries; ++i) {
        ManifestEntry entry;
        if (at >= source->end || source->end - at < sizeof(entry) ||
            !ReadEntry(source->file, at, &entry) || entry.file.sequence <= last ||
            entry.blocks > (source->end - at - sizeof(entry)) / sizeof(BepBlock))
            return 0;
        last = entry.file.sequence;
        Revision *current = records + i;
        *current = (Revision){.offset = at, .checksum = entry.checksum};
        at += sizeof(entry) + entry.blocks * sizeof(BepBlock);
        if (!entry.file.name_valid) continue;

        current->tag = Crc16CalcBlock(entry.file.name, StrLen(entry.file.name), 0);
        UInt16 *link = &heads[current->tag & 255];
        while (*link) {
            if (!probes--) return 0;
            Revision *prior = records + *link;
            if (prior->tag == current->tag) {
                ManifestEntry candidate;
                if (!reads-- || !ReadEntry(source->file, prior->offset, &candidate) ||
                    candidate.checksum != prior->checksum) return 0;
                if (!StrCompare(candidate.file.name, entry.file.name)) {
                    current->previous = *link;
                    current->next = prior->next;
                    if (prior->previous) {
                        Revision *old = records + prior->previous;
                        old->previous = DROPPED_REVISION;
                        removed += (old + 1)->offset - old->offset;
                        ++dropped;
                    }
                    break;
                }
            }
            link = &prior->next;
        }
        *link = i;
    }
    if (at != source->end || last != sequence ||
        ((UInt32)dropped * 5 < entries && removed * 5 < at)) return 0;
    return at - removed;
}

typedef struct {
    CodeSegments code;
    const PalmSha256 *native;
    FileRef file;
    Sha256 hash;
} ManifestWriter;

/* Bind the expected digest to the bytes supplied to VFS. The caller reads
 * the closed target independently before authorizing the swap. */
static Boolean WritePart(ManifestWriter *out, const void *data, UInt32 length)
{
    UInt32 actual = 0;
    if (VFSFileWrite(out->file, length, data, &actual) || actual != length) return false;
    COMPACT_CALL(out, palm_sha256_update)(out->native, &out->hash, data, length);
    return true;
}

Boolean manifest_compact(const CodeSegments *code, Manifest *source, FileRef target,
                         uint64_t indexId, uint64_t sequence, UInt32 entries,
                         const PalmSha256 *native, UInt8 digest[32])
{
    UInt32 size;
    if (!manifest_should_compact(source, entries) || !indexId || !sequence ||
        VFSFileSize(target, &size) || size) return false;
    enum { chunk = 2048 };
    Revision *records = MemPtrNew((entries + 1) * sizeof(*records) + chunk);
    if (!records) return false;
    UInt8 *buffer = (UInt8 *)(records + entries + 1);
    Boolean complete = false;
    UInt32 end = PlanCompaction(source, entries, sequence, records);
    if (!end) goto done;

    ManifestWriter out = {.code = *code, .native = native, .file = target};
    COMPACT_CALL(&out, sha256_init)(&out.hash);
    ManifestCheckpoint header[2];
    MemSet(header, sizeof(header), 0);
    header[0].format = 'PSI4';
    header[0].end = end;
    header[0].indexId = indexId;
    header[0].sequence = sequence;
    header[0].checksum = HeaderChecksum(header);
    if (!WritePart(&out, header, sizeof(header))) goto done;

    UInt32 buckets[MANIFEST_BUCKETS], at = START_OFFSET;
    MemSet(buckets, sizeof(buckets), 0);
    for (UInt16 i = 1; i <= entries; ++i) {
        Revision *record = records + i;
        if (record->previous == DROPPED_REVISION) continue;
        ManifestEntry entry;
        if (!ReadEntry(source->file, record->offset, &entry) || entry.checksum != record->checksum)
            goto done;
        if (entry.file.name_valid) {
            UInt16 bucket = PathHash(entry.file.name) & (MANIFEST_BUCKETS - 1);
            entry.older = buckets[bucket];
            buckets[bucket] = at;
            entry.checksum = Crc16CalcBlock(&entry, offsetof(ManifestEntry, checksum), 0);
        }
        /* Preserve the original version digest and block bytes, even for
         * an invalid or unusable file. Only links and header CRCs change. */
        if (!WritePart(&out, &entry, sizeof(entry))) goto done;
        at += sizeof(entry);
        UInt32 left = entry.blocks * sizeof(BepBlock);
        while (left) {
            UInt16 length = left > chunk ? chunk : (UInt16)left;
            UInt32 actual = 0;
            Err error = VFSFileRead(source->file, length, buffer, &actual);
            if ((error && error != vfsErrFileEOF) || actual != length ||
                !WritePart(&out, buffer, length)) goto done;
            at += length;
            left -= length;
        }
    }
    if (at != end) goto done;
    COMPACT_CALL(&out, palm_sha256_final)(native, &out.hash, digest);
    complete = true;
done:
    MemPtrFree(records);
    return complete;
}
