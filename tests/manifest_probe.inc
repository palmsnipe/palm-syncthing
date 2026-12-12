#define COMPACT_CALL(ctx, name) name
#define VFSFileWrite probe_write
#define VFSFileRead probe_read
#include "../src/manifest_compact.c"
#undef VFSFileRead
#undef VFSFileWrite
#undef COMPACT_CALL

/* Run history lookup with and without batching and rebuild into another
 * file. All handles refer to the probe's disposable card. */
static UInt16 __attribute__((noinline)) check_manifest_history(PalmStorage *store)
{
    UInt16 error = 0;
    FileRef file, target = vfsInvalidFileRef;
    Manifest index;
    ManifestEntry entry;
    ManifestBlocks prior;
    ManifestLinks *links = MemPtrNew(MANIFEST_LINK_BYTES(MANIFEST_CACHE_BITS));
    BepFile item = {.name_valid = 1, .size = 1, .block_size = 4};
    BepBlock block = {.hash_valid = 1, .size = 1};
    UInt32 count, size;
    uint64_t sequence;
    Boolean found;
    UInt8 expected[32], actual[32];
    CodeSegments code = {0};
    const Char *copy = "/" PROBE_DESTINATION "/PSYNC.CPY";

    CHECK(links && storage_spool_open(store, &file) == storageOk &&
          manifest_open(&index, file, 0, 0, &sequence, &count, NULL), 260);
    StrCopy(item.name, "hot.bin");
    for (UInt16 i = 1; i <= 40; ++i) {
        item.sequence = i;
        block.hash[0] = i;
        manifest_begin_file(&index);
        CHECK(manifest_add_block(&index, &block) && index.end == index.begin &&
              manifest_end_file(&index, &item), 261);
        if (i == 1 || i == 39) {
            CHECK(manifest_find_checked(&index, item.name, &entry, &found) && found &&
                  manifest_advertise(&index, i), 262);
            if (i == 1) MemMove(store->previousVersion, entry.version, sizeof(entry.version));
        }
    }
    CHECK(manifest_checkpoint(&index, 1, 40), 263);
    UInt32 saved = index.end;
    /* A short write of a one-block entry must stay outside the checkpoint. */
    item.sequence++;
    manifest_begin_file(&index);
    CHECK(manifest_add_block(&index, &block) &&
          FtrSet(PROBE_CREATOR, PROBE_FAIL, FAIL_REUSE_WRITE) == errNone &&
          !manifest_end_file(&index, &item) && index.end == saved, 264);
    CHECK(FtrSet(PROBE_CREATOR, PROBE_FAIL, FAIL_ENTRY_READ) == errNone &&
          !manifest_open(&index, file, 1, 40, &sequence, &count, NULL), 265);
    MemSet(links, MANIFEST_LINK_BYTES(MANIFEST_CACHE_BITS), 0);
    links->bits = MANIFEST_CACHE_BITS;
    CHECK(manifest_open(&index, file, 1, 40, &sequence, &count, links) &&
          sequence == 40 && count == 40 && VFSFileSize(file, &size) == errNone && size == saved, 266);
    ManifestLink *first = LinkSlot(&index, START_OFFSET);
    CHECK(first->offset == START_OFFSET && (first->older & LINK_SUPERSEDED), 267);
    CHECK(manifest_find_advertised(&index, item.name, &entry, 1) && entry.file.sequence == 1 &&
          manifest_block(&index, 0, &block) && block.hash[0] == 1, 268);
    CHECK(manifest_find_checked(&index, item.name, &entry, &found) && found &&
          entry.file.sequence == 40 && manifest_block(&index, 0, &block) && block.hash[0] == 40, 269);
    store->originalCheck = checkPrefix;
    store->previousSize = 1;
    manifest_previous_blocks(&index, &entry, store, &prior);
    CHECK(prior.count == 1 && prior.start == START_OFFSET + sizeof(entry) &&
          manifest_block_differs(&index, &prior, 0, &block), 270);
    for (UInt16 i = 1; i < 40; ++i) CHECK(manifest_next(&index, &entry) == manifestSkip, 271);
    CHECK(manifest_next(&index, &entry) == manifestFile && entry.file.sequence == 40 &&
          manifest_next(&index, &entry) == manifestDone, 272);
    /* A live alias blocks the path until its tombstone arrives. Preserve both
     * spellings, a nameless entry and a block list spanning multiple reads. */
    StrCopy(item.name, "HOT.BIN");
    manifest_begin_file(&index);
    CHECK(manifest_add_block(&index, &block) && manifest_end_file(&index, &item) &&
          !manifest_find_checked(&index, "hot.bin", &entry, &found), 273);
    item.sequence++;
    item.deleted = 1;
    item.size = 0;
    manifest_begin_file(&index);
    CHECK(manifest_end_file(&index, &item), 274);
    item.sequence++;
    item.name_valid = 0;
    manifest_begin_file(&index);
    CHECK(manifest_end_file(&index, &item), 274);
    item.sequence++;
    item.deleted = 0;
    item.name_valid = 1;
    item.size = 200;
    StrCopy(item.name, "big.bin");
    manifest_begin_file(&index);
    for (UInt16 i = 0; i < 50; ++i) {
        block.offset = i * 4;
        block.size = 4;
        block.hash[0] = i;
        CHECK(manifest_add_block(&index, &block), 275);
    }
    CHECK(manifest_end_file(&index, &item) && manifest_checkpoint(&index, 1, 44) &&
          manifest_open(&index, file, 1, 44, &sequence, &count, NULL) &&
          count == 44 && manifest_should_compact(&index, count), 275);
    CHECK(VFSFileOpen(store->volume, copy, vfsModeReadWrite | vfsModeCreate, &target) == errNone &&
          FtrSet(PROBE_CREATOR, PROBE_FAIL, FAIL_REUSE_WRITE) == errNone &&
          !manifest_compact(&code, &index, target, 1, sequence, count, &store->nativeHash, expected) &&
          VFSFileClose(target) == errNone, 276);
    CHECK(VFSFileOpen(store->volume, copy, vfsModeReadWrite | vfsModeTruncate, &target) == errNone &&
          manifest_compact(&code, &index, target, 1, sequence, count, &store->nativeHash, expected) &&
          VFSFileClose(target) == errNone, 277);
    CHECK(VFSFileOpen(store->volume, copy, vfsModeReadWrite, &target) == errNone &&
          hash_handle(store, target, actual) == storageOk && digest_equal(actual, expected) &&
          manifest_open(&index, target, 1, 44, &sequence, &count, NULL) && count == 6 &&
          sequence == 44 && !manifest_should_compact(&index, count), 278);
    CHECK(manifest_find_checked(&index, "hot.bin", &entry, &found) && found &&
          entry.file.sequence == 40 &&
          manifest_find_advertised(&index, "hot.bin", &entry, 39) &&
          manifest_block(&index, 0, &block) && block.hash[0] == 39 &&
          manifest_find_checked(&index, "big.bin", &entry, &found) && found &&
          entry.blocks == 50 && manifest_block(&index, 49, &block) && block.hash[0] == 49, 279);
done:
    store->originalCheck = checkDone;
    store->previousSize = 0;
    MemSet(store->previousVersion, sizeof(store->previousVersion), 0);
    if (links) MemPtrFree(links);
    if (target) VFSFileClose(target);
    (void)VFSFileDelete(store->volume, copy);
    storage_spool_close(store);
    (void)VFSFileDelete(store->volume, "/" PROBE_DESTINATION "/" SPOOL);
    return error;
}
