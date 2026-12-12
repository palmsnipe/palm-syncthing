#include "storage.h"

#ifdef PALMSYNCTHING_BENCHMARK
#define COUNT_STORAGE(store, field) (++(store)->field)
#define PROFILE_STORAGE(store, field, operation) do { \
    UInt32 startTicks = TimGetTicks(); \
    operation; \
    (store)->field += TimGetTicks() - startTicks; \
} while (0)
#else
#define COUNT_STORAGE(store, field) ((void)0)
#define PROFILE_STORAGE(store, field, operation) do { operation; } while (0)
#endif

#define INTERNAL_PREFIX "PSYNC."
#define MARKER "PSYNC.ID"
#define SPOOL "PSYNC.IDX"
#define CATALOG "PSYNC.C00"
#define JOURNAL_DIR "PSYNC.JRN"
#define JOURNAL_GUARD "PSYNCJR1"
#define JOURNAL_PATH_SIZE (STORAGE_ROOT_MAX + sizeof("/" JOURNAL_DIR "/PSYNC.J0"))
#define JOURNAL_A "PSYNC.J0"
#define JOURNAL_B "PSYNC.J1"
#define JOURNAL_TEMP "PSYNC.JT"
#define TEMP_NAME "PSYNC.NEW"
#define BACKUP_NAME "PSYNC.OLD"
/* PSYNC02 combines four legacy buckets in each catalog file. */
#define CATALOG_COMPACT_MASK 0x3f
#define COMPONENT_MAX STORAGE_DEST_MAX
#define INTERNAL_PATH_SIZE (STORAGE_ROOT_MAX + sizeof("/PSYNC.C00"))
#define FULL_PATH_SIZE (STORAGE_ROOT_MAX + 1 + STORAGE_PATH_MAX + sizeof(TEMP_NAME))
#define FILE_SIZE_MAX 0x7fffffffUL
#define JOURNAL_STARTED 1
#define JOURNAL_READY 2
#define JOURNAL_DELETE 3
#define JOURNAL_PATCH 4
#define JOURNAL_COMPACT 5
#define VERSIONS ".stversions"
#define ARCHIVE_DIR_SIZE (STORAGE_ROOT_MAX + sizeof("/" VERSIONS "/") + 64)
#define ARCHIVE_FILE_SIZE (ARCHIVE_DIR_SIZE + sizeof("/4294967295"))

typedef struct {
    Char magic[8];
    UInt8 scope[STORAGE_BINDING_SIZE];
    StorageBinding binding;
} CardMarker;

typedef struct {
    UInt8 version[STORAGE_DIGEST_SIZE];
    UInt8 digest[STORAGE_DIGEST_SIZE];
} CatalogBaseline;

typedef struct {
    Char path[STORAGE_PATH_MAX + 1];
    CatalogBaseline baseline;
} CatalogRecord;

typedef struct {
    CatalogRecord item;
    UInt8 hash[STORAGE_DIGEST_SIZE];
} CatalogRow;

_Static_assert(sizeof(CatalogRow) == sizeof(CatalogRecord) + STORAGE_DIGEST_SIZE,
               "Catalog rows must match the existing on-card format");
_Static_assert(sizeof(CatalogRecord) == STORAGE_PATH_MAX + 1 + 2 * STORAGE_DIGEST_SIZE,
               "The catalog path and digests must be packed");

typedef struct {
    UInt16 older;
    CatalogBaseline baseline;
    Char path[];
} CachedCatalogRecord;

enum { catalogPages = 4, pageShift = 14, pageMask = (1U << pageShift) - 1 };
_Static_assert(STORAGE_SCAN_CACHE_SIZE / 4 + 2 < (1UL << pageShift),
               "Cache page offsets must fit alongside the page number");

typedef struct StorageScanCache {
    UInt16 used, heads[256], next;
    UInt8 compact[32], bypass[32];
    UInt8 *pages[catalogPages];
    CatalogRow batch[8];
    UInt8 records[];
} StorageScanCache;

typedef struct {
    CatalogRecord installed;
    UInt8 previousDigest[STORAGE_DIGEST_SIZE];
    UInt8 stage;
    UInt8 replacing;
} JournalRecord;

typedef struct {
    Boolean exists;
    UInt8 digest[STORAGE_DIGEST_SIZE];
} PathDigest;

static StorageResult from_vfs(Err error)
{
    if (error == errNone) return storageOk;
    if (error == vfsErrVolumeBadRef) return storageNoCard;
    if (error == vfsErrVolumeFull) return storageFull;
    if (error == vfsErrBadName || error == vfsErrNameShortened) return storageUnsafePath;
    return storageIo;
}

static Boolean missing(Err error)
{
    return error == vfsErrFileNotFound || error == vfsErrDirectoryNotFound;
}

static Boolean bytes_equal(const void *a, const void *b, UInt16 count)
{
    return MemCmp(a, b, count) == 0;
}

static Boolean digest_equal(const UInt8 *a, const UInt8 *b)
{
    return bytes_equal(a, b, STORAGE_DIGEST_SIZE);
}

static unsigned char upper_ascii(unsigned char c)
{
    return c >= 'a' && c <= 'z' ? c - ('a' - 'A') : c;
}

static Boolean ascii_prefix_equal(const Char *a, const Char *b, UInt16 count)
{
    UInt16 i;
    for (i = 0; i < count; ++i)
        if (!a[i] || upper_ascii(a[i]) != upper_ascii(b[i])) return false;
    return true;
}

static Boolean valid_component(const Char *component, UInt16 length)
{
    UInt16 stem = 0;

    if (!length || component[0] == ' ' ||
        component[length - 1] == ' ' || component[length - 1] == '.' ||
        ascii_prefix_equal(component, INTERNAL_PREFIX, sizeof(INTERNAL_PREFIX) - 1) ||
        (length == sizeof(VERSIONS) - 1 &&
         ascii_prefix_equal(component, VERSIONS, sizeof(VERSIONS) - 1)) ||
        (length == 9 && ascii_prefix_equal(component, ".stfolder", 9)) ||
        (length == 9 && ascii_prefix_equal(component, ".stignore", 9)))
        return false;

    while (stem < length && component[stem] != '.') ++stem;
    switch (stem) {
    case 3:
        if (ascii_prefix_equal(component, "CON", 3) || ascii_prefix_equal(component, "PRN", 3) ||
            ascii_prefix_equal(component, "AUX", 3) || ascii_prefix_equal(component, "NUL", 3))
            return false;
        break;
    case 4:
        if ((ascii_prefix_equal(component, "COM", 3) || ascii_prefix_equal(component, "LPT", 3)) &&
            component[3] >= '0' && component[3] <= '9') return false;
        break;
    }
    return true;
}

const Char *storage_path_error(const Char *relative)
{
    UInt16 i, component = 0;

    for (i = 0; relative && i <= STORAGE_PATH_MAX; ++i) {
        unsigned char c = (unsigned char)relative[i];
        if (c == '/' || !c) {
            UInt16 length = i - component;
            if (length > COMPONENT_MAX) return "Name exceeds 63 bytes:";
            if (!valid_component(relative + component, length)) break;
            if (!c) return NULL;
            component = i + 1;
        } else if (c < 32 || c > 126 || c == '"' || c == '*' || c == ':' || c == '<' ||
                   c == '>' || c == '?' || c == '\\' || c == '|' || c == '~') {
            break;
        }
    }
    return "Unsupported SD path:";
}

Boolean storage_path_valid(const Char *relative)
{
    return storage_path_error(relative) == NULL;
}

Boolean storage_destination_valid(const Char *destination)
{
    return destination && StrLen(destination) <= STORAGE_DEST_MAX && storage_path_valid(destination);
}

static void destination_root(Char *output, const Char *destination)
{
    output[0] = '/';
    StrCopy(output + 1, destination);
}

static void rooted_path(Char *output, const Char *root, const Char *relative)
{
    UInt16 length = StrLen(root);
    StrCopy(output, root);
    output[length] = '/';
    StrCopy(output + length + 1, relative);
}

static void full_path(const PalmStorage *store, Char *output, const Char *relative)
{
    rooted_path(output, store->root, relative);
}

static const Char *base_name(const Char *path)
{
    const Char *base = path;
    while (*path) {
        if (*path++ == '/') base = path;
    }
    return base;
}

static void sibling_path(Char *output, const Char *path, const Char *sibling)
{
    UInt16 length = (UInt16)(base_name(path) - path);
    MemMove(output, path, length);
    StrCopy(output + length, sibling);
}

static Boolean supported_volume(UInt16 volume)
{
    VolumeInfoType info;
    if (VFSVolumeInfo(volume, &info) != errNone) return false;
    if (info.attributes & (vfsVolumeAttrReadOnly | vfsVolumeAttrHidden | vfsVolumeAttrNonRemovable))
        return false;
    return info.fsType == vfsFilesystemType_VFAT;
}

static Boolean has_vfs(void)
{
    UInt32 version;
    return FtrGet(sysFileCVFSMgr, vfsFtrIDVersion, &version) == errNone;
}

UInt16 storage_list_cards(UInt16 *refs, UInt16 capacity)
{
    UInt32 iterator = vfsIteratorStart;
    UInt16 volume, count = 0;

    if (!has_vfs()) return 0;
    while (count < capacity && iterator != vfsIteratorStop &&
           VFSVolumeEnumerate(&volume, &iterator) == errNone)
        if (supported_volume(volume)) refs[count++] = volume;
    return count;
}

StorageResult storage_card_label(UInt16 volume, Char *label, UInt16 length)
{
    if (!has_vfs() || !supported_volume(volume)) return storageNoCard;
    if (!length) return storageIo;
    return from_vfs(VFSVolumeGetLabel(volume, label, length));
}

static Err finish_handle(FileRef file, Err error)
{
    Err closed = VFSFileClose(file);
    return error == errNone ? closed : error;
}

static Err read_exact(FileRef file, void *buffer, UInt32 size)
{
    UInt32 received = 0;
    Err error = VFSFileRead(file, size, buffer, &received);
    if ((error == errNone || error == vfsErrFileEOF) && received == size) return errNone;
    return error == errNone ? vfsErrBadData : error;
}

static Err write_exact(FileRef file, const void *data, UInt32 size)
{
    UInt32 written = 0;
    Err error = VFSFileWrite(file, size, data, &written);
    if (error == errNone && written != size) error = vfsErrVolumeFull;
    return error;
}

static Err read_fixed(UInt16 volume, const Char *path, void *data, UInt32 length)
{
    FileRef file = vfsInvalidFileRef;
    UInt32 size = 0;
    Err error = VFSFileOpen(volume, path, vfsModeRead, &file);
    if (error != errNone) return error;
    error = VFSFileSize(file, &size);
    if (error == errNone) error = size == length ? read_exact(file, data, length) : vfsErrBadData;
    return finish_handle(file, error);
}

static Err remove_owned(UInt16 volume, const Char *path)
{
    Err error = VFSFileDelete(volume, path);
    return missing(error) ? errNone : error;
}

/* Create first so an unexpected existing file is never overwritten. */
static Err write_new(UInt16 volume, const Char *path, const void *data, UInt32 length)
{
    FileRef file = vfsInvalidFileRef;
    Err error = VFSFileCreate(volume, path);
    if (error != errNone) return error;
    error = VFSFileOpen(volume, path, vfsModeWrite, &file);
    if (error == errNone) error = finish_handle(file, write_exact(file, data, length));
    if (error != errNone) (void)remove_owned(volume, path);
    return error;
}

static StorageResult exact_existing(PalmStorage *store, UInt16 volume, Char *path, UInt32 *attributes,
                                    Boolean *exists);

static Err read_marker(UInt16 volume, const Char *root, CardMarker *marker)
{
    Char path[INTERNAL_PATH_SIZE];
    rooted_path(path, root, MARKER);
    Err error = read_fixed(volume, path, marker, sizeof(*marker));
    if (error == errNone && (!bytes_equal(marker->magic, "PSYNC0", 6) ||
        (marker->magic[6] != '1' && marker->magic[6] != '2') || marker->magic[7]))
        return vfsErrBadData;
    return error;
}

static StorageResult marker_absent(UInt16 volume, const Char *root)
{
    Char path[INTERNAL_PATH_SIZE];
    FileRef file;
    rooted_path(path, root, MARKER);
    Err error = VFSFileOpen(volume, path, vfsModeRead, &file);
    if (missing(error)) return storageOk;
    if (error != errNone) return from_vfs(error);
    error = VFSFileClose(file);
    return error == errNone ? storageOverlap : from_vfs(error);
}

/* Validate every component, since a FAT alias can occur in a parent directory. */
static StorageResult check_destination(UInt16 volume, Char *root, Boolean protectParents)
{
    for (Char *end = root + 1; ; ++end) {
        Boolean last = !*end;
        if (!last && *end != '/') continue;
        *end = 0;
        UInt32 attributes;
        Boolean exists;
        StorageResult status = exact_existing(NULL, volume, root, &attributes, &exists);
        if (status == storageOk) {
            if (!exists) status = last ? storageMissing : storageParentMissing;
            else if (!(attributes & vfsFileAttrDirectory)) status = storageConflict;
            else if (!last && protectParents) status = marker_absent(volume, root);
        }
        if (!last) *end = '/';
        if (last || status != storageOk) return status;
    }
}

static Boolean folder_component(UInt32 attributes, const Char *name, UInt16 available)
{
    return (attributes & (vfsFileAttrDirectory | vfsFileAttrLink | vfsFileAttrVolumeLabel)) ==
           vfsFileAttrDirectory && StrLen(name) <= available && !StrChr(name, '/') &&
           storage_destination_valid(name);
}

/* Search only paths that could themselves be destinations. Share the entry
 * buffer across levels. Each recursive step appends at least two bytes. */
static StorageResult inspect_destination(UInt16 volume, Char *root, Char *name, Boolean *occupied)
{
    FileRef directory;
    Err error = VFSFileOpen(volume, root, vfsModeRead, &directory);
    if (error != errNone) return from_vfs(error);
    UInt16 length = StrLen(root);
    UInt32 iterator = vfsIteratorStart;
    StorageResult status = storageOk;
    while (iterator != vfsIteratorStop && status == storageOk) {
        FileInfoType info = {.nameP = name, .nameBufLen = 256};
        error = VFSDirEntryEnumerate(directory, &iterator, &info);
        if (error == expErrEnumerationEmpty) break;
        if (error != errNone) { status = from_vfs(error); break; }
        if ((info.attributes & vfsFileAttrVolumeLabel) || !StrCompare(name, ".") ||
            !StrCompare(name, "..")) continue;
        if (!StrCaselessCompare(name, MARKER)) { status = storageOverlap; break; }
        if (occupied) {
            if (ascii_prefix_equal(name, INTERNAL_PREFIX, sizeof(INTERNAL_PREFIX) - 1) ||
                !StrCaselessCompare(name, VERSIONS)) {
                status = storageConflict;
                break;
            }
            *occupied = true;
        }
        if (length < STORAGE_ROOT_MAX && folder_component(info.attributes, name, STORAGE_ROOT_MAX - length - 1)) {
            root[length] = '/';
            StrCopy(root + length + 1, name);
            status = inspect_destination(volume, root, name, NULL);
            root[length] = 0;
        }
    }
    error = VFSFileClose(directory);
    return status == storageOk ? from_vfs(error) : status;
}

StorageResult storage_bind(UInt16 volume, const Char *destination,
                           const UInt8 proposedId[STORAGE_BINDING_SIZE], Boolean adopt,
                           StorageBinding *binding)
{
    CardMarker marker;
    Sha256 hash;
    UInt8 digest[STORAGE_DIGEST_SIZE];
    UInt32 seconds, ticks;
    Char root[STORAGE_ROOT_MAX + 1], path[INTERNAL_PATH_SIZE];
    if (!storage_destination_valid(destination)) return storageUnsafePath;
    if (!has_vfs() || !supported_volume(volume)) return storageNoCard;
    destination_root(root, destination);
    StorageResult status = check_destination(volume, root, true);
    Boolean created = status == storageMissing;
    Err error;
    if (created) {
        error = VFSDirCreate(volume, root);
        if (error == vfsErrFileAlreadyExists) return storageConflict;
        if (error != errNone) return from_vfs(error);
    } else {
        if (status != storageOk) return status;
        error = read_marker(volume, root, &marker);
        if (error == errNone) {
            if (!bytes_equal(marker.scope, proposedId, sizeof(marker.scope))) return storageOverlap;
            *binding = marker.binding;
            return storageOk;
        }
        if (!missing(error)) return storageConflict;
        Boolean occupied = false;
        Char name[256];
        status = inspect_destination(volume, root, name, &occupied);
        if (status != storageOk) return status;
        if (occupied && !adopt) return storageAdoptionRequired;
    }

    /* This is a local card discriminator, not a secret or cryptographic seed. */
    seconds = TimGetSeconds();
    ticks = TimGetTicks();
    sha256_init(&hash);
    sha256_update(&hash, proposedId, sizeof(marker.scope));
    sha256_update(&hash, &seconds, sizeof(seconds));
    sha256_update(&hash, &ticks, sizeof(ticks));
    sha256_update(&hash, &volume, sizeof(volume));
    sha256_update(&hash, root, StrLen(root));
    sha256_final(&hash, digest);
    MemMove(marker.magic, "PSYNC02", sizeof(marker.magic));
    MemMove(marker.scope, proposedId, sizeof(marker.scope));
    MemMove(marker.binding.id, digest, sizeof(marker.binding.id));
    rooted_path(path, root, MARKER);
    error = write_new(volume, path, &marker, sizeof(marker));
    if (error == errNone) *binding = marker.binding;
    else if (created) (void)VFSFileDelete(volume, root);
    return from_vfs(error);
}

Boolean storage_binding_matches(UInt16 volume, const Char *destination, const StorageBinding *binding)
{
    if (!storage_destination_valid(destination) || !supported_volume(volume)) return false;
    Char root[STORAGE_ROOT_MAX + 1];
    CardMarker marker;
    destination_root(root, destination);
    return read_marker(volume, root, &marker) == errNone &&
           bytes_equal(marker.binding.id, binding->id, sizeof(binding->id));
}

StorageResult storage_create_destination(UInt16 volume, const Char *destination)
{
    if (!storage_destination_valid(destination)) return storageUnsafePath;
    if (!supported_volume(volume)) return storageNoCard;
    Char root[STORAGE_ROOT_MAX + 1];
    destination_root(root, destination);
    StorageResult status = check_destination(volume, root, true);
    if (status == storageOk) return storageConflict;
    if (status != storageMissing) return status;
    Err error = VFSDirCreate(volume, root);
    return error == vfsErrFileAlreadyExists ? storageConflict : from_vfs(error);
}

StorageResult storage_list_folders(UInt16 volume, const Char *parent, UInt32 first,
                                   Char names[STORAGE_FOLDER_PAGE][STORAGE_DEST_MAX + 1],
                                   UInt16 *count, Boolean *more)
{
    *count = 0;
    *more = false;
    if (!supported_volume(volume)) return storageNoCard;
    if (*parent && !storage_destination_valid(parent)) return storageUnsafePath;
    Char root[STORAGE_ROOT_MAX + 1], name[256];
    destination_root(root, parent);
    if (*parent) {
        StorageResult status = check_destination(volume, root, false);
        if (status != storageOk) return status;
    }
    UInt16 length = StrLen(parent);
    UInt16 available = STORAGE_DEST_MAX - length;
    if (length && available) --available;
    FileRef directory;
    Err error = VFSFileOpen(volume, root, vfsModeRead, &directory);
    if (error != errNone) return from_vfs(error);
    UInt32 iterator = vfsIteratorStart;
    while (iterator != vfsIteratorStop) {
        FileInfoType info = {.nameP = name, .nameBufLen = sizeof(name)};
        error = VFSDirEntryEnumerate(directory, &iterator, &info);
        if (error == expErrEnumerationEmpty) { error = errNone; break; }
        if (error != errNone) break;
        if (!folder_component(info.attributes, name, available)) continue;
        if (first) { --first; continue; }
        if (*count == STORAGE_FOLDER_PAGE) { *more = true; break; }
        StrCopy(names[(*count)++], name);
    }
    return from_vfs(finish_handle(directory, error));
}

/* FAT opens case aliases and generated short names. Check the actual
 * long name in the parent even when the open succeeded. */
static StorageResult check_spelling(PalmStorage *store, UInt16 volume, Char *path)
{
    FileRef directory;
    UInt32 iterator = vfsIteratorStart;
    Char name[256];
    FileInfoType info;
    const Char *basename = base_name(path);
    UInt16 separator = (UInt16)(basename - path - 1);
    Err error;

    if (separator == 0) {
        error = VFSFileOpen(volume, "/", vfsModeRead, &directory);
    } else {
        path[separator] = 0;
        error = VFSFileOpen(volume, path, vfsModeRead, &directory);
        path[separator] = '/';
    }
    if (error != errNone) return from_vfs(error);

    info.nameP = name;
    info.nameBufLen = sizeof(name);
    error = errNone;
    while (iterator != vfsIteratorStop) {
        error = VFSDirEntryEnumerate(directory, &iterator, &info);
        if (error != errNone) break;
        if (store) COUNT_STORAGE(store, directoryProbes);
        /* Validated paths are ASCII. Compare the bytes directly, including
         * case, without a string manager call for every directory entry. */
        const Char *a = name, *b = basename;
        while (*a && *a == *b) { ++a; ++b; }
        if (*a == *b) return from_vfs(VFSFileClose(directory));
    }
    (void)VFSFileClose(directory);
    return error == errNone || error == expErrEnumerationEmpty ? storageConflict : from_vfs(error);
}

/* Hand off only an exclusive file with the exact name. An existing reader
 * can prevent that open. Still check the spelling and let the caller
 * resolve conflicts before requiring a handle for the actual read. */
static StorageResult open_existing(PalmStorage *store, UInt16 volume, Char *path,
                                   UInt32 *attributes, Boolean *exists, FileRef *original)
{
    FileRef file;
    *exists = false;
    if (original) *original = vfsInvalidFileRef;
    UInt16 mode = original ? vfsModeRead | vfsModeExclusive : vfsModeRead;
    Err error = VFSFileOpen(volume, path, mode, &file);
    if (missing(error)) return storageOk;
    if (original && (error == vfsErrFilePermissionDenied || error == vfsErrFileStillOpen)) {
        error = VFSFileOpen(volume, path, vfsModeRead, &file);
        original = NULL;
    }
    if (error) return from_vfs(error);
    error = VFSFileGetAttributes(file, attributes);
    if (!original || error) error = finish_handle(file, error);
    if (error) return from_vfs(error);
    *exists = true;
    StorageResult status = (*attributes & vfsFileAttrLink) ? storageUnsafePath :
        check_spelling(store, volume, path);
    if (original) {
        if (status == storageOk && (*attributes & vfsFileAttrDirectory)) status = storageConflict;
        if (status == storageOk) *original = file;
        else {
            error = VFSFileClose(file);
            if (error) return from_vfs(error);
        }
    }
    return status;
}

static StorageResult exact_existing(PalmStorage *store, UInt16 volume, Char *path, UInt32 *attributes,
                                    Boolean *exists)
{
    return open_existing(store, volume, path, attributes, exists, NULL);
}

static StorageResult check_directories(PalmStorage *store, Char *path, Boolean includeLast,
                                       Boolean create)
{
    Char *part = path + StrLen(store->root) + 1;
    for (; *part; ++part) {
        Boolean last = part[1] == 0;
        Boolean exists;
        UInt32 attributes;
        StorageResult status;
        Err error = errNone;

        if (*part != '/' && !(last && includeLast)) continue;
        if (!last) *part = 0;
        status = exact_existing(store, store->volume, path, &attributes, &exists);
        if (status == storageOk) {
            if (exists && !(attributes & vfsFileAttrDirectory)) status = storageConflict;
            if (!exists) {
                if (create) error = VFSDirCreate(store->volume, path);
                else status = storageMissing;
            }
        }
        if (!last) *part = '/';
        if (status != storageOk) return status;
        if (error != errNone) return from_vfs(error);
    }
    return storageOk;
}

static StorageResult hash_handle(const PalmStorage *store, FileRef file,
                                 UInt8 digest[STORAGE_DIGEST_SIZE])
{
    Sha256 hash;
    UInt8 buffer[2048];
    UInt32 remaining;
    Err error = VFSFileSize(file, &remaining);
    if (error != errNone) return from_vfs(error);
    if (remaining) {
        error = VFSFileSeek(file, vfsOriginBeginning, 0);
        if (error != errNone) return from_vfs(error);
    }
    sha256_init(&hash);
    while (remaining) {
        UInt32 count = remaining > sizeof(buffer) ? sizeof(buffer) : remaining;
        error = read_exact(file, buffer, count);
        if (error != errNone) return from_vfs(error);
        palm_sha256_update(&store->nativeHash, &hash, buffer, count);
        remaining -= count;
    }
    palm_sha256_final(&store->nativeHash, &hash, digest);
    return storageOk;
}

static StorageResult read_path_digest(PalmStorage *store, Char *path, PathDigest *result,
                                      FileRef *keep)
{
    FileRef file = vfsInvalidFileRef;
    UInt32 attributes;
    Err error;
    if (keep) *keep = vfsInvalidFileRef;
    StorageResult status = open_existing(store, store->volume, path, &attributes, &result->exists, &file);
    if (status != storageOk || !result->exists) return status;
    if (!file) return storageIo;
    status = hash_handle(store, file, result->digest);
    if (status == storageOk && keep) {
        *keep = file;
        return storageOk;
    }
    error = VFSFileClose(file);
    return status == storageOk ? from_vfs(error) : status;
}

static UInt8 __attribute__((noinline)) catalog_bucket(const PalmStorage *store, const Char *path)
{
    UInt32 hash = 2166136261UL;
    while (*path) hash = (hash ^ (UInt8)*path++) * 16777619UL;
    return (hash >> 24) & store->catalogMask;
}

static void catalog_path(const PalmStorage *store, Char *output, UInt8 bucket)
{
    static const Char hex[] = "0123456789ABCDEF";
    Char name[] = CATALOG;
    name[sizeof(name) - 3] = hex[bucket >> 4];
    name[sizeof(name) - 2] = hex[bucket & 15];
    full_path(store, output, name);
}

void storage_cache_catalog(PalmStorage *store, Boolean enable)
{
    if (store->scanCache) {
        for (UInt16 i = 1; i < catalogPages; ++i)
            if (store->scanCache->pages[i]) MemPtrFree(store->scanCache->pages[i]);
        MemPtrFree(store->scanCache);
    }
    store->scanCache = enable ? MemPtrNew(STORAGE_SCAN_CACHE_SIZE) : NULL;
    if (store->scanCache) {
        MemSet(store->scanCache, offsetof(StorageScanCache, batch), 0);
        store->scanCache->pages[0] = store->scanCache->records;
    }
}

/* A 16-bit link holds a two-bit page and an offset in four-byte units.
 * Reserve links 0 and 1 for uncached and end-of-list. Pages stay below
 * Palm's single-allocation limit, and no record straddles a page. */
static CachedCatalogRecord *cache_item(StorageScanCache *cache, UInt16 link)
{
    UInt16 at = link - 2;
    return (void *)(cache->pages[at >> pageShift] + ((at & pageMask) << 2));
}

static UInt16 cache_reserve(StorageScanCache *cache, UInt16 bytes)
{
    UInt16 page = cache->used >> pageShift;
    UInt16 offset = (cache->used & pageMask) << 2;
    UInt16 capacity = STORAGE_SCAN_CACHE_SIZE - (page ? 0 : sizeof(*cache));
    bytes = (bytes + 3) & ~3U;
    if (offset + bytes > capacity) {
        if (++page == catalogPages) return 0;
        if (!cache->pages[page]) {
            /* Keep the 64 KiB receive reserve, 64 KiB LZ4 history and
             * space for the record buffer and allocation overhead. */
            UInt32 freeBytes, largest;
            if (MemHeapFreeBytes(MemPtrHeapID(cache), &freeBytes, &largest) ||
                freeBytes < STORAGE_SCAN_CACHE_SIZE + 160UL * 1024 ||
                largest < STORAGE_SCAN_CACHE_SIZE) return 0;
            cache->pages[page] = MemPtrNew(STORAGE_SCAN_CACHE_SIZE);
            if (!cache->pages[page]) return 0;
        }
        cache->used = page << pageShift;
    }
    UInt16 link = cache->used + 2;
    cache->used += bytes >> 2;
    return link;
}

static CachedCatalogRecord *catalog_cached(StorageScanCache *cache, UInt16 head, const Char *path)
{
    while (head > 1) {
        CachedCatalogRecord *item = cache_item(cache, head);
        if (StrCompare(path, item->path) == 0) return item;
        head = item->older;
    }
    return NULL;
}

static UInt16 catalog_cache_record(StorageScanCache *cache, UInt8 number, UInt16 head,
                                   const CatalogRecord *record)
{
    /* Buckets are append logs. Keep only the newest baseline for each path,
     * both when warming the cache and when appending during a scan. */
    CachedCatalogRecord *item = catalog_cached(cache, head, record->path);
    if (!item) {
        UInt16 link = cache_reserve(cache, offsetof(CachedCatalogRecord, path) + StrLen(record->path) + 1);
        if (!link) {
            /* Rebuilding this bucket cannot fit again in this pass. */
            cache->bypass[number / 8] |= 1U << (number % 8);
            return 0;
        }
        item = cache_item(cache, link);
        item->older = head;
        StrCopy(item->path, record->path);
        head = link;
    }
    MemMove(&item->baseline, &record->baseline, sizeof(item->baseline));
    return head;
}

/* Bucketed append logs keep per-file lookups short with bounded memory. Each
 * record has a checksum. Readers ignore an incomplete append at the tail. */
static Err lookup_bucket(PalmStorage *store, StorageScanCache *cache, const Char *path,
                         CatalogBaseline *baseline, Boolean *found)
{
    Char bucket[INTERNAL_PATH_SIZE];
    UInt8 computedHash[STORAGE_DIGEST_SIZE];
    FileRef file = vfsInvalidFileRef;
    CatalogRow single;
    Err error;
    const UInt8 number = catalog_bucket(store, path);
    if (cache && (cache->bypass[number / 8] & (1U << (number % 8)))) cache = NULL;
    UInt16 head = cache ? cache->heads[number] : 0;
    *found = false;
    if (head) {
        COUNT_STORAGE(store, catalogHits);
        const CachedCatalogRecord *item = catalog_cached(cache, head, path);
        if (item) {
            MemMove(baseline, &item->baseline, sizeof(*baseline));
            *found = true;
        }
        return errNone;
    }
    /* A bucket can be reused only after every complete row is validated.
     * Offset 0 means uncached, and 1 is the end of the list. */
    UInt16 start = cache ? cache->used : 0;
    head = cache ? 1 : 0;
    catalog_path(store, bucket, number);
    COUNT_STORAGE(store, catalogOpens);
    error = VFSFileOpen(store->volume, bucket, vfsModeRead, &file);
    if (missing(error)) {
        if (cache) cache->heads[number] = 1;
        return errNone;
    }
    if (error != errNone) return error;
    CatalogRow *row = NULL;
    UInt16 pending = 0, unique = 0;
    UInt32 rows = 0;
    Boolean eof = false;
    /* A forced reload bypasses cached baselines, but can borrow the same
     * scratch space without reading or changing any cached bucket links. */
    StorageScanCache *scratch = store->scanCache;
    const UInt16 capacity = scratch ? sizeof(scratch->batch) : sizeof(single);
    while (error == errNone) {
        if (!pending) {
            if (eof) break;
            row = scratch ? scratch->batch : &single;
            UInt32 received = 0;
            do {
                UInt32 count = 0;
                COUNT_STORAGE(store, catalogReads);
                error = VFSFileRead(file, capacity - received, (UInt8 *)row + received, &count);
                if (error == errNone && !count) {
                    error = VFSFileEOF(file);
                    if (error == errNone) error = vfsErrBadData;
                }
                received += count;
            } while (error == errNone && received < capacity);
            if (error != errNone && error != vfsErrFileEOF) break;
            eof = error == vfsErrFileEOF;
            error = errNone;
            pending = received / sizeof(single);
            if (!pending) break;
        }
        palm_sha256_digest(&store->nativeHash, &row->item, sizeof(row->item), computedHash);
        if (!digest_equal(row->hash, computedHash) || row->item.path[STORAGE_PATH_MAX] != 0 ||
            !storage_path_valid(row->item.path)) {
            error = vfsErrBadData;
            break;
        }
        if (StrCompare(path, row->item.path) == 0) {
            MemMove(baseline, &row->item.baseline, sizeof(*baseline));
            *found = true;
        }
        if (head) {
            UInt16 before = cache->used;
            head = catalog_cache_record(cache, number, head, &row->item);
            if (cache->used != before) ++unique;
            ++rows;
        }
        ++row;
        --pending;
    }
    error = finish_handle(file, error);
    if (cache) {
        if (!head || error != errNone) cache->used = start;
        else {
            cache->heads[number] = head;
            if (rows >= 12 && unique <= 64 && rows >= 3UL * unique)
                cache->compact[number / 8] |= 1U << (number % 8);
        }
    }
    return error;
}

static Err catalog_read(PalmStorage *store, const Char *path, CatalogBaseline *baseline, Boolean *found)
{
    Err error;
    PROFILE_STORAGE(store, catalogLookupTicks,
        error = lookup_bucket(store, store->scanCache, path, baseline, found));
    return error;
}

static Err append_row(const PalmStorage *store, const CatalogRecord *record)
{
    Char bucket[INTERNAL_PATH_SIZE];
    CatalogRow row;
    const UInt32 recordSize = sizeof(row);
    FileRef file = vfsInvalidFileRef;
    UInt32 size = 0, end;
    Err error;
    const UInt8 number = catalog_bucket(store, record->path);
    StorageScanCache *cache = store->scanCache;
    UInt16 head = cache ? cache->heads[number] : 0;
    if (head) cache->heads[number] = 0;
    catalog_path(store, bucket, number);
    error = VFSFileOpen(store->volume, bucket, vfsModeReadWrite | vfsModeCreate, &file);
    if (error != errNone) return error;
    row.item = *record;
    palm_sha256_digest(&store->nativeHash, &row.item, sizeof(row.item), row.hash);
    error = VFSFileSize(file, &size);
    end = size - (size % recordSize);
    if (error == errNone && end > FILE_SIZE_MAX - recordSize) error = vfsErrVolumeFull;
    if (error == errNone && end != size) error = VFSFileResize(file, end);
    if (error == errNone) error = VFSFileSeek(file, vfsOriginBeginning, (Int32)end);
    /* Garnet reports EOF when seeking exactly to the append point. */
    if (error == vfsErrFileEOF) {
        UInt32 position = 0;
        error = VFSFileTell(file, &position);
        if (error == errNone && position != end) error = vfsErrBadData;
    }
    if (error == errNone) error = write_exact(file, &row, recordSize);
    error = finish_handle(file, error);
    if (head && error == errNone)
        cache->heads[number] = catalog_cache_record(cache, number, head, record);
    return error;
}

static Err catalog_append(PalmStorage *store, const CatalogRecord *record)
{
    Err error;
    PROFILE_STORAGE(store, catalogAppendTicks, error = append_row(store, record));
    return error;
}

static void journal_path(const PalmStorage *store, Char *path, const Char *name)
{
    if (store->journal < journalActive) full_path(store, path, name);
    else {
        full_path(store, path, JOURNAL_DIR "/");
        StrCat(path, name);
    }
}

/* Checksum the journal independently of the FAT directory entry so recovery
 * cannot interpret short/corrupt data as a path to delete. */
static Err read_journal(const PalmStorage *store, const Char *name, JournalRecord *record)
{
    UInt8 buffer[sizeof(*record) + STORAGE_DIGEST_SIZE], digest[STORAGE_DIGEST_SIZE];
    Char path[JOURNAL_PATH_SIZE];
    journal_path(store, path, name);
    Err error = read_fixed(store->volume, path, buffer, sizeof(buffer));
    if (error != errNone) return error;
    palm_sha256_digest(&store->nativeHash, buffer, sizeof(*record), digest);
    if (!digest_equal(buffer + sizeof(*record), digest)) return vfsErrBadData;
    MemMove(record, buffer, sizeof(*record));
    if (record->installed.path[STORAGE_PATH_MAX] != 0 || !storage_path_valid(record->installed.path) ||
        record->replacing > 1)
        return vfsErrBadData;
    return errNone;
}

static Err ensure_absent(UInt16 volume, const Char *path)
{
    FileRef file = vfsInvalidFileRef;
    Err error = VFSFileOpen(volume, path, vfsModeRead, &file);
    if (missing(error)) return errNone;
    return error == errNone ? finish_handle(file, vfsErrFileAlreadyExists) : error;
}

/* A root guard and the per-file records use the same publication protocol.
 * A closed, checked JT is renamed only within its own directory. */
static Err publish_marker(PalmStorage *store, const Char *name, const UInt8 *buffer, UInt16 length)
{
    UInt8 checked[sizeof(JournalRecord) + STORAGE_DIGEST_SIZE];
    Char path[JOURNAL_PATH_SIZE];
    journal_path(store, path, JOURNAL_TEMP);
    Err error;
    PROFILE_STORAGE(store, journalWriteTicks,
        error = write_new(store->volume, path, buffer, length));
    if (error) return error;
    /* Compare the entire closed file, including the checksum, with the
     * original serialized bytes before publishing the marker. */
    PROFILE_STORAGE(store, journalCheckTicks,
        error = read_fixed(store->volume, path, checked, length));
    if (!error && !bytes_equal(checked, buffer, length)) error = vfsErrBadData;
    if (!error) {
        PROFILE_STORAGE(store, journalRenameTicks,
            error = VFSFileRename(store->volume, path, name));
        /* On Garnet the last slot of a FAT directory can be renamed even
         * when VFS reports a generic error. Require both postconditions.
         * Leave other errors (including removal) for offline recovery. */
        if (error == vfsErrFileGeneric && !ensure_absent(store->volume, path)) {
            journal_path(store, path, name);
            if (!read_fixed(store->volume, path, checked, length) &&
                bytes_equal(checked, buffer, length)) {
                COUNT_STORAGE(store, verifiedRenames);
                return errNone;
            }
        }
        return error;
    }
    (void)remove_owned(store->volume, path);
    return error;
}

static Err write_journal(PalmStorage *store, const Char *name, const JournalRecord *record)
{
    /* Any intervening transaction, including a deletion or compaction,
     * ends a run of fresh root downloads. */
    store->rootBackupAbsent = false;
    if (store->journal == journalCreate) {
        Char directory[INTERNAL_PATH_SIZE];
        full_path(store, directory, JOURNAL_DIR);
        Err error = VFSDirCreate(store->volume, directory);
        if (error) return error;
        store->journal = journalReady;
    }
    if (store->journal == journalReady) {
        /* Older builds reject this short J1 and cannot mistake an interrupted
         * nested transaction for a clean folder. Publish once per pass. */
        Err error = publish_marker(store, JOURNAL_B, (const UInt8 *)JOURNAL_GUARD,
                                   sizeof(JOURNAL_GUARD) - 1);
        if (error) return error;
    }
    if (store->journal != journalRoot) store->journal = journalActive;
    UInt8 buffer[sizeof(*record) + STORAGE_DIGEST_SIZE];
    MemMove(buffer, record, sizeof(*record));
    palm_sha256_digest(&store->nativeHash, buffer, sizeof(*record), buffer + sizeof(*record));
    return publish_marker(store, name, buffer, sizeof(buffer));
}

static void journal_cleared(PalmStorage *store)
{
    if (store->journal == journalActive) store->journal = journalClean;
}

static Err clear_journal(PalmStorage *store)
{
    Char path[JOURNAL_PATH_SIZE];
    Err error;
    PROFILE_STORAGE(store, journalCleanupTicks, {
        journal_path(store, path, JOURNAL_A);
        error = remove_owned(store->volume, path);
        if (error == errNone) {
            journal_path(store, path, JOURNAL_B);
            error = remove_owned(store->volume, path);
        }
    });
    if (!error) journal_cleared(store);
    return error;
}

#include "storage_patch.inc"
#include "storage_compact.inc"

static StorageResult recover(PalmStorage *store, Boolean readyAbsent)
{
    Char final[FULL_PATH_SIZE], backup[FULL_PATH_SIZE], temporary[FULL_PATH_SIZE];
    PathDigest current, old;
    JournalRecord record;
    StorageResult status;
    journal_path(store, temporary, JOURNAL_TEMP);
    if (remove_owned(store->volume, temporary) != errNone) return storageRecoveryNeeded;
    Err error = readyAbsent ? vfsErrFileNotFound : read_journal(store, JOURNAL_B, &record);

    if (!missing(error) && error != errNone) return storageRecoveryNeeded;
    if (!error && record.stage == JOURNAL_COMPACT) return recover_compaction(store, &record);
    /* An orphan backup might be the only copy of a local index. Never
     * recreate that index without a marker identifying the destination. */
    full_path(store, backup, META_OLD);
    if (ensure_absent(store->volume, backup)) return storageRecoveryNeeded;
    full_path(store, temporary, META_NEW);
    if (remove_owned(store->volume, temporary)) return storageRecoveryNeeded;
    if (missing(error)) {
        error = read_journal(store, JOURNAL_A, &record);
        if (missing(error)) return storageOk;
        if (error != errNone || record.stage != JOURNAL_STARTED) return storageRecoveryNeeded;
        full_path(store, final, record.installed.path);
        status = check_directories(store, final, false, false);
        if (status != storageOk) return storageRecoveryNeeded;
        sibling_path(temporary, final, TEMP_NAME);
        error = remove_owned(store->volume, temporary);
        if (error == errNone) error = clear_journal(store);
        return error == errNone ? storageOk : storageRecoveryNeeded;
    }
    if (record.stage == JOURNAL_PATCH) return recover_patch(store, &record);
    if (record.stage != JOURNAL_READY && record.stage != JOURNAL_DELETE)
        return storageRecoveryNeeded;

    full_path(store, final, record.installed.path);
    status = check_directories(store, final, false, false);
    if (status != storageOk) return storageRecoveryNeeded;
    sibling_path(backup, final, BACKUP_NAME);
    sibling_path(temporary, final, TEMP_NAME);
    status = read_path_digest(store, final, &current, NULL);
    if (status != storageOk) return storageRecoveryNeeded;
    status = read_path_digest(store, backup, &old, NULL);
    if (status != storageOk) return storageRecoveryNeeded;
    if (record.stage == JOURNAL_DELETE) {
        if (old.exists || (current.exists && !digest_equal(current.digest, record.previousDigest)))
            return storageRecoveryNeeded;
        error = current.exists ? remove_owned(store->volume, final) : errNone;
        if (error == errNone) error = clear_journal(store);
        return error == errNone ? storageOk : storageRecoveryNeeded;
    }
    if (old.exists && (!record.replacing || !digest_equal(old.digest, record.previousDigest)))
        return storageRecoveryNeeded;

    if (current.exists && digest_equal(current.digest, record.installed.baseline.digest)) {
        /* The full verified new file reached its destination. */
        error = catalog_append(store, &record.installed);
        if (error == errNone && old.exists) error = remove_owned(store->volume, backup);
    } else if (current.exists && (!record.replacing || !digest_equal(current.digest, record.previousDigest))) {
        return storageRecoveryNeeded;
    } else if (old.exists && !current.exists) {
        error = VFSFileRename(store->volume, backup, base_name(final));
    } else if (old.exists || (!current.exists && record.replacing)) {
        return storageRecoveryNeeded;
    } else {
        error = errNone;
    }
    if (error == errNone) error = remove_owned(store->volume, temporary);
    if (error == errNone) error = clear_journal(store);
    return error == errNone ? storageOk : storageRecoveryNeeded;
}

/* Decide which layout owns recovery before removing anything. A live
 * transaction in both locations, a missing guard or an unreadable marker
 * requires inspection. Never mix a legacy J0 with a nested J1. */
static StorageResult recover_folder(PalmStorage *store)
{
    Char path[JOURNAL_PATH_SIZE];
    UInt32 attributes;
    Boolean exists, readyAbsent = false;
    full_path(store, path, JOURNAL_DIR);
    if (exact_existing(store, store->volume, path, &attributes, &exists) != storageOk ||
        (exists && !(attributes & vfsFileAttrDirectory))) return storageRecoveryNeeded;
    if (exists) {
        UInt8 guard[sizeof(JOURNAL_GUARD) - 1];
        full_path(store, path, JOURNAL_B);
        Err error = read_fixed(store->volume, path, guard, sizeof(guard));
        if (!error) {
            if (!bytes_equal(guard, JOURNAL_GUARD, sizeof(guard))) return storageRecoveryNeeded;
            full_path(store, path, JOURNAL_A);
            if (ensure_absent(store->volume, path)) return storageRecoveryNeeded;
            /* A failed guard rename may have left both names. Only an
             * exact duplicate is disposable alongside the published guard. */
            full_path(store, path, JOURNAL_TEMP);
            error = read_fixed(store->volume, path, guard, sizeof(guard));
            if (!missing(error) && (error || !bytes_equal(guard, JOURNAL_GUARD, sizeof(guard)) ||
                                    remove_owned(store->volume, path))) return storageRecoveryNeeded;
            store->journal = journalActive;
            if (recover(store, false) != storageOk) return storageRecoveryNeeded;
            full_path(store, path, JOURNAL_B);
            if (remove_owned(store->volume, path)) return storageRecoveryNeeded;
            store->journal = journalReady;
            return storageOk;
        }
        /* A normal legacy J1 is longer than the guard. recover() verifies
         * the full record, including its checksum, before acting on it. */
        readyAbsent = missing(error);
        if (!readyAbsent && error != vfsErrBadData) return storageRecoveryNeeded;
        full_path(store, path, JOURNAL_DIR "/" JOURNAL_A);
        if (ensure_absent(store->volume, path)) return storageRecoveryNeeded;
        full_path(store, path, JOURNAL_DIR "/" JOURNAL_B);
        if (ensure_absent(store->volume, path)) return storageRecoveryNeeded;
        full_path(store, path, JOURNAL_DIR "/" JOURNAL_TEMP);
        if (remove_owned(store->volume, path)) return storageRecoveryNeeded;
    }
    StorageResult result = recover(store, readyAbsent);
    if (result == storageOk) store->journal = exists ? journalReady : journalCreate;
    return result;
}

void storage_init(PalmStorage *store)
{
    MemSet(store, sizeof(*store), 0);
}

StorageResult storage_open(PalmStorage *store, const Char *destination,
                           const StorageBinding *binding)
{
    UInt32 iterator = vfsIteratorStart;
    UInt16 volume, match = vfsInvalidVolRef;
    CardMarker marker;
    StorageResult status;

    if (!storage_destination_valid(destination)) return storageUnsafePath;
    if (!has_vfs()) return storageNoCard;
    storage_close(store);
    destination_root(store->root, destination);
    while (iterator != vfsIteratorStop && VFSVolumeEnumerate(&volume, &iterator) == errNone) {
        if (!supported_volume(volume) || read_marker(volume, store->root, &marker) != errNone ||
            !bytes_equal(marker.binding.id, binding->id, sizeof(binding->id))) continue;
        status = check_destination(volume, store->root, true);
        if (status != storageOk) return status;
        if (match != vfsInvalidVolRef) return storageConflict;
        match = volume;
        store->catalogMask = marker.magic[6] == '2' ? CATALOG_COMPACT_MASK : 0xff;
    }
    if (match == vfsInvalidVolRef) return storageNoCard;
    store->volume = match;
    palm_sha256_open(&store->nativeHash);
    status = recover_folder(store);
    if (status != storageOk) storage_close(store);
    return status;
}

void storage_on_unmount(PalmStorage *store, UInt16 volume)
{
    /* The notification is sent after VFS has invalidated every opened handle. */
    if (store->volume == volume) {
        release_patch(store);
        storage_cache_catalog(store, false);
        palm_sha256_close(&store->nativeHash);
        storage_init(store);
    }
}

StorageResult storage_spool_open(PalmStorage *store, FileRef *spool)
{
    Err error;
    *spool = vfsInvalidFileRef;
    if (!store->volume) return storageNoCard;
    storage_spool_close(store);
    Char path[INTERNAL_PATH_SIZE];
    full_path(store, path, SPOOL);
    error = VFSFileOpen(store->volume, path, vfsModeReadWrite | vfsModeCreate,
                        &store->spool);
    if (error == errNone) *spool = store->spool;
    else store->spool = vfsInvalidFileRef;
    return from_vfs(error);
}

void storage_spool_close(PalmStorage *store)
{
    if (store->spool) {
        (void)VFSFileClose(store->spool);
        store->spool = vfsInvalidFileRef;
    }
}

StorageResult storage_local_index(PalmStorage *store, FileRef *file)
{
    Char path[INTERNAL_PATH_SIZE];
    full_path(store, path, "PSYNC.LOC");
    return from_vfs(VFSFileOpen(store->volume, path, vfsModeReadWrite | vfsModeCreate, file));
}

StorageResult storage_open_directory(PalmStorage *store, const Char *relative, FileRef *file)
{
    Char path[FULL_PATH_SIZE];
    if (*relative) {
        if (!storage_path_valid(relative)) return storageUnsafePath;
        full_path(store, path, relative);
    } else {
        StrCopy(path, store->root);
    }
    return from_vfs(VFSFileOpen(store->volume, path, vfsModeRead, file));
}

StorageResult storage_open_local(PalmStorage *store, const Char *relative, FileRef *file)
{
    Char path[FULL_PATH_SIZE];
    if (!storage_path_valid(relative)) return storageUnsafePath;
    full_path(store, path, relative);
    Err error = VFSFileOpen(store->volume, path, vfsModeRead | vfsModeExclusive, file);
    return missing(error) ? storageMissing : from_vfs(error);
}

Boolean storage_scanned_unchanged(PalmStorage *store, const Char *path, UInt32 size)
{
    FileRef file;
    UInt32 actual, attributes;
    if (storage_open_local(store, path, &file) != storageOk) return false;
    Boolean matches = VFSFileGetAttributes(file, &attributes) == errNone &&
        !(attributes & (vfsFileAttrDirectory | vfsFileAttrLink)) &&
        VFSFileSize(file, &actual) == errNone && actual == size;
    return VFSFileClose(file) == errNone && matches;
}

StorageResult storage_local_baseline(PalmStorage *store, const Char *path, UInt8 version[32],
                                     UInt8 digest[32], Boolean *found)
{
    CatalogBaseline record;
    Err error = catalog_read(store, path, &record, found);
    if (error == errNone && *found) {
        MemMove(version, record.version, sizeof(record.version));
        MemMove(digest, record.digest, sizeof(record.digest));
    }
    return from_vfs(error);
}

StorageResult storage_track_local(PalmStorage *store, const Char *path, const UInt8 version[32],
                                  const UInt8 digest[32])
{
    CatalogRecord record;
    MemSet(&record, sizeof(record), 0);
    StrCopy(record.path, path);
    MemMove(record.baseline.version, version, sizeof(record.baseline.version));
    MemMove(record.baseline.digest, digest, sizeof(record.baseline.digest));
    return from_vfs(catalog_append(store, &record));
}

StorageResult storage_make_directory(PalmStorage *store, const Char *path)
{
    Char full[FULL_PATH_SIZE];
    if (!store->volume) return storageNoCard;
    if (!storage_path_valid(path)) return storageUnsafePath;
    full_path(store, full, path);
    return check_directories(store, full, true, true);
}

FileRef storage_open_verified_block(PalmStorage *store, const Char *path, UInt32 offset,
                                    UInt32 size, const UInt8 hash[32])
{
    if (!store->volume || !size || offset > FILE_SIZE_MAX ||
        size > FILE_SIZE_MAX - offset || !storage_path_valid(path)) return vfsInvalidFileRef;
    Char full[FULL_PATH_SIZE];
    full_path(store, full, path);
    UInt32 attributes;
    Boolean exists;
    FileRef file;
    if (check_directories(store, full, false, false) != storageOk ||
        open_existing(store, store->volume, full, &attributes, &exists, &file) != storageOk ||
        !file) return vfsInvalidFileRef;
    if (VFSFileSeek(file, vfsOriginBeginning, (Int32)offset) == errNone) {
        Sha256 state;
        UInt8 buffer[4096], actual[STORAGE_DIGEST_SIZE];
        UInt32 left = size;
        sha256_init(&state);
        while (left) {
            UInt32 length = left > sizeof(buffer) ? sizeof(buffer) : left;
            if (read_exact(file, buffer, length) != errNone) break;
            palm_sha256_update(&store->nativeHash, &state, buffer, length);
            left -= length;
        }
        palm_sha256_final(&store->nativeHash, &state, actual);
        /* Keep the same exclusive read handle between verification and sending. */
        if (!left && digest_equal(actual, hash) &&
            VFSFileSeek(file, vfsOriginBeginning, (Int32)offset) == errNone)
            return file;
    }
    VFSFileClose(file);
    return vfsInvalidFileRef;
}

static void archive_directory(const PalmStorage *store, const Char *relative, Char *path)
{
    static const Char hex[] = "0123456789abcdef";
    Sha256 hash;
    UInt8 digest[32];
    sha256_init(&hash);
    for (; *relative; ++relative) {
        UInt8 folded = upper_ascii((UInt8)*relative);
        sha256_update(&hash, &folded, 1);
    }
    palm_sha256_final(&store->nativeHash, &hash, digest);
    full_path(store, path, VERSIONS "/");
    Char *name = path + StrLen(path);
    for (UInt16 i = 0; i < sizeof(digest); ++i) {
        *name++ = hex[digest[i] >> 4];
        *name++ = hex[digest[i] & 15];
    }
    *name = 0;
}

static UInt32 archive_stamp(const Char *name)
{
    UInt32 value = 0;
    for (UInt16 i = 0; i < 10; ++i) {
        if (name[i] < '0' || name[i] > '9' || value > UINT32_MAX / 10 ||
            (value == UINT32_MAX / 10 && name[i] > (Char)('0' + UINT32_MAX % 10)))
            return 0;
        value = value * 10 + (name[i] - '0');
    }
    return name[10] ? 0 : value;
}

/* Find the newest stamp below a bound, or the oldest stamps above it
 * in ascending order when collecting a pruning batch. */
static Err archive_find(UInt16 volume, const Char *path, UInt32 limit, UInt16 batch,
                        UInt32 *stamps, UInt16 *count)
{
    Char name[64];
    FileInfoType info;
    UInt32 iterator = vfsIteratorStart;
    FileRef directory;
    MemSet(stamps, (batch ? batch : 1) * sizeof(*stamps), 0);
    if (count) *count = 0;
    Err error = VFSFileOpen(volume, path, vfsModeRead, &directory);
    if (missing(error)) return errNone;
    if (error != errNone) return error;
    info.nameP = name;
    info.nameBufLen = sizeof(name);
    while (iterator != vfsIteratorStop) {
        error = VFSDirEntryEnumerate(directory, &iterator, &info);
        if (error == expErrEnumerationEmpty) { error = errNone; break; }
        if (error != errNone) break;
        if (info.attributes & (vfsFileAttrDirectory | vfsFileAttrLink)) continue;
        UInt32 stamp = archive_stamp(name);
        if (!stamp) continue;
        if (count && *count < UINT16_MAX) ++*count;
        if (!batch) {
            if ((!limit || stamp < limit) && stamp > stamps[0]) stamps[0] = stamp;
        } else if (stamp > limit && (!stamps[batch - 1] || stamp < stamps[batch - 1])) {
            for (UInt16 i = 0; stamp && i < batch; ++i) {
                if (!stamps[i] || stamp < stamps[i]) {
                    UInt32 displaced = stamps[i];
                    stamps[i] = stamp;
                    stamp = displaced;
                }
            }
        }
    }
    return finish_handle(directory, error);
}

static Err copy_verified(PalmStorage *store, FileRef source, const Char *temporary,
                         const UInt8 *expected)
{
    UInt8 buffer[4096], digest[STORAGE_DIGEST_SIZE];
    UInt32 remaining;
    Sha256 hash;
    Err error = VFSFileSize(source, &remaining);
    if (error == errNone && remaining) error = VFSFileSeek(source, vfsOriginBeginning, 0);
    if (error != errNone) return error;
    error = VFSFileCreate(store->volume, temporary);
    if (error != errNone) return error;
    FileRef output;
    error = VFSFileOpen(store->volume, temporary, vfsModeWrite, &output);
    if (error == errNone) {
        sha256_init(&hash);
        while (remaining && error == errNone) {
            UInt32 count = remaining > sizeof(buffer) ? sizeof(buffer) : remaining;
            error = read_exact(source, buffer, count);
            if (error == errNone) error = write_exact(output, buffer, count);
            if (error == errNone && expected)
                palm_sha256_update(&store->nativeHash, &hash, buffer, count);
            remaining -= count;
        }
        if (error == errNone && expected) {
            palm_sha256_final(&store->nativeHash, &hash, digest);
            if (!digest_equal(expected, digest)) error = vfsErrBadData;
        }
        error = finish_handle(output, error);
    }
    if (error != errNone) (void)remove_owned(store->volume, temporary);
    return error;
}

static void prune_archive(const PalmStorage *store, Char *directory)
{
    Retention policy = {.mode = store->versioning, .now = TimGetSeconds(), .keep = 3};
    if (archive_find(store->volume, directory, 0, 0, &policy.newest, &policy.count) ||
        (policy.mode == VERSIONING_TRASH && policy.count <= 1) ||
        (policy.mode == VERSIONING_SIMPLE && policy.count <= policy.keep))
        return;
    Char path[ARCHIVE_FILE_SIZE];
    UInt32 stamp = 0, stamps[16];
    UInt16 batch = sizeof(stamps) / sizeof(stamps[0]);
    while (archive_find(store->volume, directory, stamp, batch, stamps, NULL) == errNone) {
        for (UInt16 i = 0; i < batch; ++i) {
            stamp = stamps[i];
            if (!stamp) return;
            if (retention_keep(&policy, stamp)) continue;
            StrPrintF(path, "%s/%010lu", directory, stamp);
            if (remove_owned(store->volume, path) != errNone) return;
        }
    }
}

static Err archive_previous(PalmStorage *store)
{
    Char directory[ARCHIVE_DIR_SIZE], temporary[ARCHIVE_FILE_SIZE], final[12];
    archive_directory(store, store->path, directory);
    StorageResult status = check_directories(store, directory, true, true);
    if (status != storageOk) return status == storageFull ? vfsErrVolumeFull : vfsErrBadData;
    UInt32 newest;
    Err error = archive_find(store->volume, directory, 0, 0, &newest, NULL);
    if (error != errNone) return error;
    UInt32 stamp = TimGetSeconds();
    if (stamp <= newest) {
        if (newest == UINT32_MAX) return vfsErrBadData;
        stamp = newest + 1;
    }
    StrPrintF(final, "%010lu", stamp);
    rooted_path(temporary, directory, TEMP_NAME);
    error = remove_owned(store->volume, temporary);
    if (error == errNone)
        error = copy_verified(store, store->previous, temporary, store->previousDigest);
    if (error != errNone) return error;
    Char dest[ARCHIVE_FILE_SIZE];
    rooted_path(dest, directory, final);
    Boolean exists;
    UInt32 attributes;
    if (exact_existing(store, store->volume, dest, &attributes, &exists) != storageOk || exists)
        error = vfsErrFileAlreadyExists;
    else error = VFSFileRename(store->volume, temporary, final);
    if (error != errNone) (void)remove_owned(store->volume, temporary);
    return error;
}

StorageResult storage_version_find(PalmStorage *store, const Char *relative,
                                   UInt32 before, UInt32 *stamp)
{
    if (!store->volume) return storageNoCard;
    if (!storage_path_valid(relative)) return storageUnsafePath;
    Char directory[ARCHIVE_DIR_SIZE];
    archive_directory(store, relative, directory);
    return from_vfs(archive_find(store->volume, directory, before, 0, stamp, NULL));
}

StorageResult storage_version_restore(PalmStorage *store, const Char *relative,
                                      UInt32 stamp, const Char *copy)
{
    if (!store->volume) return storageNoCard;
    if (!stamp || !storage_path_valid(relative) || !storage_path_valid(copy))
        return storageUnsafePath;
    Char directory[ARCHIVE_DIR_SIZE], archive[ARCHIVE_FILE_SIZE];
    Char destination[FULL_PATH_SIZE], temporary[FULL_PATH_SIZE];
    archive_directory(store, relative, directory);
    StorageResult result = check_directories(store, directory, true, false);
    if (result != storageOk) return result;
    StrPrintF(archive, "%s/%010lu", directory, stamp);
    full_path(store, destination, copy);
    result = check_directories(store, destination, false, false);
    if (result != storageOk) return result;
    if (ensure_absent(store->volume, destination) != errNone) return storageConflict;
    FileRef source;
    Err error = VFSFileOpen(store->volume, archive, vfsModeRead | vfsModeExclusive, &source);
    if (error != errNone) return from_vfs(error);
    sibling_path(temporary, destination, "PSYNC.CPY");
    Err copied = copy_verified(store, source, temporary, NULL);
    error = VFSFileClose(source);
    if (copied != errNone) return from_vfs(copied);
    /* We own the copy now, even if closing the archive fails. */
    if (error == errNone) error = VFSFileRename(store->volume, temporary, base_name(destination));
    if (error != errNone) (void)remove_owned(store->volume, temporary);
    return from_vfs(error);
}

StorageResult storage_delete_received(PalmStorage *store, const Char *path)
{
    CatalogBaseline record;
    Boolean tracked;
    if (!store->volume) return storageNoCard;
    if (!storage_path_valid(path)) return storageUnsafePath;
    Char final[FULL_PATH_SIZE];
    full_path(store, final, path);
    /* FAT can resolve a renamed parent even when the leaf still matches. */
    StorageResult status = check_directories(store, final, false, false);
    if (status == storageMissing) return storageOk;
    if (status != storageOk) return status;
    /* Re-read the baseline before a destructive operation, even if the
     * preceding scan has already validated and cached this bucket. */
    Err error;
    PROFILE_STORAGE(store, catalogLookupTicks,
        error = lookup_bucket(store, NULL, path, &record, &tracked));
    if (error) return from_vfs(error);
    PathDigest current;
    /* Archive the same exclusive file we just hashed. */
    FileRef original;
    status = read_path_digest(store, final, &current, &original);
    if (status != storageOk || !current.exists) return status;
    if (!tracked || !digest_equal(record.digest, current.digest)) {
        error = VFSFileClose(original);
        return error ? from_vfs(error) : storageConflict;
    }
    StrCopy(store->path, path);
    MemMove(store->previousDigest, record.digest, sizeof(record.digest));
    store->previous = original;
    error = finish_handle(original, archive_previous(store));
    store->previous = vfsInvalidFileRef;
    store->path[0] = 0;
    if (error != errNone) return from_vfs(error);
    JournalRecord journal;
    MemSet(&journal, sizeof(journal), 0);
    StrCopy(journal.installed.path, path);
    MemMove(journal.previousDigest, record.digest, sizeof(record.digest));
    journal.stage = JOURNAL_DELETE;
    error = write_journal(store, JOURNAL_B, &journal);
    if (error != errNone) return from_vfs(error);
    error = remove_owned(store->volume, final);
    if (error == errNone) error = clear_journal(store);
    if (error == errNone && store->versioning != VERSIONING_OFF) {
        Char directory[ARCHIVE_DIR_SIZE];
        archive_directory(store, path, directory);
        prune_archive(store, directory);
    }
    return error == errNone ? storageOk : storageRecoveryNeeded;
}

static StorageResult prepare_temporary(PalmStorage *store)
{
    Char final[FULL_PATH_SIZE], backup[FULL_PATH_SIZE], temporary[FULL_PATH_SIZE];
    JournalRecord journal;
    Err error;

    MemSet(&journal, sizeof(journal), 0);
    StrCopy(journal.installed.path, store->path);
    MemMove(journal.installed.baseline.version, store->version, sizeof(store->version));
    MemMove(journal.previousDigest, store->previousDigest, sizeof(store->previousDigest));
    journal.stage = JOURNAL_STARTED;
    journal.replacing = store->replacing;

    full_path(store, final, store->path);
    sibling_path(temporary, final, TEMP_NAME);
    /* A fresh publication never touches OLD. Share its absence check only
     * across consecutive clean installs in the same root. Always check NEW
     * before publishing J0, which authorizes removal of that file on reset. */
    Boolean reuse = store->rootBackupAbsent && store->journal == journalClean &&
                    !store->replacing && !StrChr(store->path, '/');
    error = errNone;
    if (!reuse) {
        sibling_path(backup, final, BACKUP_NAME);
        error = ensure_absent(store->volume, backup);
    }
    if (error == errNone) error = ensure_absent(store->volume, temporary);
    if (error == errNone) error = write_journal(store, JOURNAL_A, &journal);
    if (error == errNone) {
        store->stageStarted = true;
        error = VFSFileCreate(store->volume, temporary);
        if (error == errNone) store->ownsTemporary = true;
        if (error == errNone) error = VFSFileOpen(store->volume, temporary, vfsModeWrite, &store->file);
    }
    if (error != errNone) {
        storage_file_abort(store);
        return error == vfsErrFileAlreadyExists ? storageRecoveryNeeded : from_vfs(error);
    }
    store->written = 0;
    sha256_init(&store->digest);
    return storageOk;
}

StorageResult storage_file_begin(PalmStorage *store, const Char *path, UInt32 size,
                                 const UInt8 version[STORAGE_DIGEST_SIZE], Boolean expectAbsent,
                                 UInt32 firstBlockSize)
{
    Char final[FULL_PATH_SIZE];
    CatalogBaseline record;
    Boolean found, exists;
    UInt32 attributes;
    StorageResult status;
    Err error;

    if (!store->volume) return storageNoCard;
    if (store->path[0]) return storageIo;
    if (!storage_path_valid(path) || size > FILE_SIZE_MAX) return storageUnsafePath;
    full_path(store, final, path);
    status = check_directories(store, final, false, true);
    if (status != storageOk) return status;
    /* A multi-block update might need write access for an in-place
     * patch. Decide that only after reading its current catalog record. */
    Boolean canPatch = store->versioning == VERSIONING_OFF && firstBlockSize && firstBlockSize < size;
    FileRef original = vfsInvalidFileRef;
    status = open_existing(store, store->volume, final, &attributes, &exists,
                           canPatch || expectAbsent ? NULL : &original);
    if (status != storageOk) return status;
    if (exists && expectAbsent) return storageConflict;
    /* Reuse validated buckets for new paths. A replacement must still
     * load its current baseline from the card under the normal checks. */
    PROFILE_STORAGE(store, catalogLookupTicks,
        error = lookup_bucket(store, exists ? NULL : store->scanCache, path, &record, &found));
    if (error || (exists && (!found || (attributes & vfsFileAttrDirectory))) ||
        (!exists && found && !store->allowMissing)) {
        if (original) error = finish_handle(original, error);
        if (error) return error == vfsErrBadData ? storageRecoveryNeeded : from_vfs(error);
        return storageConflict;
    }

    StrCopy(store->path, path);
    MemMove(store->version, version, sizeof(store->version));
    MemSet(store->previousDigest, sizeof(store->previousDigest), 0);
    store->size = size;
    store->replacing = exists;
    store->writableOriginal = false;
    store->originalCheck = checkDone;
    if (!exists) return prepare_temporary(store);

    if (original) {
        store->previous = original;
    } else if (canPatch && !digest_equal(record.version, version) &&
        VFSFileOpen(store->volume, final, vfsModeReadWrite, &store->previous) == errNone) {
        store->writableOriginal = true;
        error = errNone;
    } else {
        error = VFSFileOpen(store->volume, final, vfsModeRead | vfsModeExclusive, &store->previous);
    }
    if (error == errNone) error = VFSFileSize(store->previous, &store->previousSize);
    if (error != errNone) {
        storage_file_abort(store);
        return from_vfs(error);
    }
    MemMove(store->previousDigest, record.digest, sizeof(store->previousDigest));
    if (size != store->previousSize) store->writableOriginal = false;
    MemMove(store->previousVersion, record.version, sizeof(store->previousVersion));
    store->previousOffset = 0;
    /* Only stage early when the first block might be reusable. A whole
     * single-block replacement already has its old hash in the catalog. */
    if (firstBlockSize && firstBlockSize <= size && firstBlockSize <= store->previousSize &&
        (firstBlockSize < size || size < store->previousSize) &&
        !digest_equal(store->version, store->previousVersion)) {
        store->originalCheck = checkPrefix;
        return prepare_temporary(store);
    }
    store->originalCheck = checkOriginal;
    sha256_init(&store->digest);
    return storageChecking;
}

static Err read_original(PalmStorage *store, UInt8 *buffer, UInt16 count)
{
#ifdef PALMSYNCTHING_BENCHMARK
    UInt32 started = TimGetTicks();
#endif
    Err error = read_exact(store->previous, buffer, count);
    if (error != errNone) return error;
    store->previousOffset += count;
#ifdef PALMSYNCTHING_BENCHMARK
    if (store->originalCheck != checkDone) {
        store->readTicks += TimGetTicks() - started;
        ++store->readCalls;
        store->checkBytes += count;
        if (store->originalCheck == checkPrefix) store->combinedBytes += count;
    }
#endif
    return errNone;
}

static StorageResult verify_original_step(PalmStorage *store, Sha256 *original,
                                          UInt8 *buffer, UInt16 capacity)
{
    UInt8 current[STORAGE_DIGEST_SIZE];
    UInt32 remaining = store->previousSize - store->previousOffset;
    if (remaining) {
        UInt16 count = remaining > capacity ? capacity : (UInt16)remaining;
        Boolean save = store->patch && patch_slice(store->patch, store->previousOffset, &count);
        Err error = read_original(store, buffer, count);
        if (!error && save) {
            error = write_exact(store->file, buffer, count);
            if (!error) palm_sha256_update(&store->nativeHash, &store->digest, buffer, count);
#ifdef PALMSYNCTHING_BENCHMARK
            if (!error) store->undoBytes += count;
#endif
        }
        if (error != errNone) {
            storage_file_abort(store);
            return from_vfs(error);
        }
#ifdef PALMSYNCTHING_BENCHMARK
        UInt32 readDone = TimGetTicks();
#endif
        palm_sha256_update(&store->nativeHash, original, buffer, count);
        /* patch_slice stops exactly at the first changed block. Save the
         * running file hash in the unused list context until readback.
         * A single block already shares its hash with the file. */
        StoragePatch *patch = store->patch;
        if (patch && store->previousOffset == patch->plan.offsets[0] &&
            store->previousOffset > patch->plan.blockSize) {
            patch->list = *original;
            patch->prefixBytes = store->previousOffset;
        }
#ifdef PALMSYNCTHING_BENCHMARK
        store->hashTicks += TimGetTicks() - readDone;
#endif
        if (count < remaining) return storageChecking;
    }

#ifdef PALMSYNCTHING_BENCHMARK
    UInt32 finalStarted = TimGetTicks();
#endif
    palm_sha256_final(&store->nativeHash, original, current);
#ifdef PALMSYNCTHING_BENCHMARK
    store->hashTicks += TimGetTicks() - finalStarted;
#endif
    if (!digest_equal(current, store->previousDigest)) {
        storage_file_abort(store);
        return storageConflict;
    }
    store->originalCheck = checkDone;
    return storageOk;
}

StorageResult storage_file_prepare_step(PalmStorage *store, UInt8 *buffer, UInt16 capacity)
{
    if (!store->volume) return storageNoCard;
    if (!store->previous || store->originalCheck != checkOriginal || !capacity) return storageIo;
    StorageResult result = verify_original_step(store,
        store->patch ? &store->patch->block : &store->digest, buffer, capacity);
    if (result != storageOk) return result;
    if (store->patch) {
        store->patch->range = 0;
        return storageOk;
    }
    if (digest_equal(store->version, store->previousVersion)) {
        storage_file_abort(store);
        return storageUnchanged;
    }
    return prepare_temporary(store);
}

static StorageResult stage_slice(PalmStorage *store, const void *data, UInt32 length,
                                 Sha256 *blockHash)
{
    Err error;
    if (!store->volume) return storageNoCard;
    if (!store->file || length > store->size - store->written) return storageIo;
    if (!length) return storageOk;
#ifdef PALMSYNCTHING_BENCHMARK
    UInt32 started = TimGetTicks();
#endif
    error = write_exact(store->file, data, length);
#ifdef PALMSYNCTHING_BENCHMARK
    UInt32 writeDone = TimGetTicks();
    store->writeTicks += writeDone - started;
    if (error == errNone) store->stagedBytes += length;
#endif
    if (error == errNone) {
        if (blockHash)
            palm_sha256_update_pair(&store->nativeHash, &store->digest, blockHash, data, length);
        else
            palm_sha256_update(&store->nativeHash, &store->digest, data, length);
#ifdef PALMSYNCTHING_BENCHMARK
        store->writeHashTicks += TimGetTicks() - writeDone;
#endif
        store->written += length;
    }
    return from_vfs(error);
}

StorageResult storage_file_write(PalmStorage *store, const void *data, UInt32 length,
                                 Sha256 *blockHash)
{
    if (store->originalCheck != checkDone) return storageIo;
    if (store->patch && (!blockHash || length > store->patch->remaining)) return storageIo;
    if (store->patch) store->patch->remaining -= length;
    return stage_slice(store, data, length, blockHash);
}

void storage_file_prefix_digest(const PalmStorage *store, UInt8 digest[STORAGE_DIGEST_SIZE])
{
    Sha256 snapshot = store->digest;
    palm_sha256_final(&store->nativeHash, &snapshot, digest);
}

/* Through the first miss, every staged byte came from the original. Save
 * that running SHA in the now-idle block context before rewinding output
 * or finishing a shorter target. The next slice checks the original tail. */
static void end_prefix(PalmStorage *store, StorageBlockCopy *copy)
{
    copy->hash = store->digest;
    store->originalCheck = checkTail;
}

StorageResult storage_file_reuse_step(PalmStorage *store, StorageBlockCopy *copy,
                                      UInt32 offset, UInt32 size, const UInt8 expected[32],
                                      UInt8 *buffer, UInt16 capacity)
{
    if (!store->volume) return storageNoCard;
    if (!store->file || !capacity || !size || offset > store->written ||
        offset > store->size || size > store->size - offset) return storageIo;
    if (store->patch) {
        StoragePatch *patch = store->patch;
        if (store->originalCheck != checkDone || patch->remaining || store->written != offset ||
            size != patch_length(&patch->plan, offset)) return storageIo;
        if (patch->range < patch->plan.count && patch->plan.offsets[patch->range] == offset) {
            ++patch->range;
            patch->remaining = size;
            return storageMissing;
        }
        /* Unchanged bytes stay in place. Verify the resulting ordered
         * block hashes before recording or advertising the new version. */
        store->written += size;
        return storageOk;
    }
    if (store->originalCheck == checkTail) {
        StorageResult result = verify_original_step(store, &copy->hash, buffer, capacity);
        if (result != storageOk) return result;
        return store->written == offset ? storageMissing : storageOk;
    }
    if (store->written - offset >= size || (!expected && store->written != offset)) return storageIo;
    Boolean prefix = store->originalCheck == checkPrefix;
    if (store->written == offset) {
        if (!store->previous) return storageMissing;
        /* A known mismatch skips staging, never the original-file check. */
        if (!expected || offset >= store->previousSize || size > store->previousSize - offset ||
            (!offset && size == store->previousSize &&
             !digest_equal(expected, store->previousDigest))) {
            if (!prefix) return storageMissing;
            end_prefix(store, copy);
            return storageChecking;
        }
        /* A mismatch rewinds only the output. Keep reading the old file
         * sequentially across block boundaries, including after a miss. */
        if (store->previousOffset != offset) {
            if (prefix) return storageIo;
            Err error = VFSFileSeek(store->previous, vfsOriginBeginning, (Int32)offset);
            if (error != errNone) return from_vfs(error);
            store->previousOffset = offset;
        }
        copy->prefix = store->digest;
        if (offset) sha256_init(&copy->hash);
    }

    UInt32 remaining = size - (store->written - offset);
    UInt16 count = remaining < capacity ? (UInt16)remaining : capacity;
    Err error = read_original(store, buffer, count);
    if (error != errNone) return from_vfs(error);
#ifdef PALMSYNCTHING_BENCHMARK
    store->reuseBytes += count;
#endif
    StorageResult result = stage_slice(store, buffer, count, offset ? &copy->hash : NULL);
    if (result != storageOk) return result;
    if (count < remaining) return storageChecking;

    UInt8 digest[STORAGE_DIGEST_SIZE];
    if (offset) palm_sha256_final(&store->nativeHash, &copy->hash, digest);
    else storage_file_prefix_digest(store, digest);
    if (digest_equal(digest, expected)) {
        if (prefix && (store->written == store->size || store->written == store->previousSize)) {
            end_prefix(store, copy);
            return storageChecking;
        }
        return storageOk;
    }

    /* Only the journaled temporary file was touched. The peer must overwrite
     * this entire range before the file can be published. */
    error = VFSFileSeek(store->file, vfsOriginBeginning, (Int32)offset);
    if (error != errNone) return from_vfs(error);
    if (prefix) end_prefix(store, copy);
    store->digest = copy->prefix;
    store->written = offset;
    return prefix ? storageChecking : storageMissing;
}

StorageResult storage_file_finish(PalmStorage *store)
{
    Char final[FULL_PATH_SIZE], backup[FULL_PATH_SIZE], temporary[FULL_PATH_SIZE];
    JournalRecord journal;
    Err error;

    if (!store->volume) return storageNoCard;
    if (store->patch || !store->file || store->originalCheck != checkDone || store->written != store->size)
        return storageIo;
    error = VFSFileClose(store->file);
    store->file = vfsInvalidFileRef;
    if (error != errNone) return from_vfs(error);

    if (store->replacing && store->versioning != VERSIONING_OFF) {
        error = archive_previous(store);
        if (error != errNone) return from_vfs(error);
    }
    MemSet(&journal, sizeof(journal), 0);
    StrCopy(journal.installed.path, store->path);
    MemMove(journal.installed.baseline.version, store->version, sizeof(store->version));
    palm_sha256_final(&store->nativeHash, &store->digest, journal.installed.baseline.digest);
    MemMove(journal.previousDigest, store->previousDigest, sizeof(store->previousDigest));
    journal.replacing = store->replacing;
    journal.stage = JOURNAL_READY;
    /* After an uncertain marker rename, only recovery may decide whether
     * the temporary file or a ready record can be discarded. */
    store->stageStarted = store->ownsTemporary = false;
    error = write_journal(store, JOURNAL_B, &journal);
    if (error != errNone) return storageRecoveryNeeded;

    full_path(store, final, store->path);
    if (store->replacing) sibling_path(backup, final, BACKUP_NAME);
    sibling_path(temporary, final, TEMP_NAME);
    store->path[0] = 0;
    if (store->previous) {
        error = VFSFileClose(store->previous);
        store->previous = vfsInvalidFileRef;
    }
    if (error == errNone && store->replacing) error = VFSFileRename(store->volume, final, BACKUP_NAME);
    if (error == errNone) error = VFSFileRename(store->volume, temporary, base_name(final));
    if (error == errNone) error = catalog_append(store, &journal.installed);
    if (error == errNone && store->replacing) error = remove_owned(store->volume, backup);
    if (error == errNone) error = clear_journal(store);
    if (!error && !store->replacing && !StrChr(journal.installed.path, '/'))
        store->rootBackupAbsent = true;
    if (error == errNone && store->replacing && store->versioning != VERSIONING_OFF) {
        Char directory[ARCHIVE_DIR_SIZE];
        archive_directory(store, journal.installed.path, directory);
        prune_archive(store, directory);
    }
    return error == errNone ? storageOk : storageRecoveryNeeded;
}

void storage_file_abort(PalmStorage *store)
{
    Char final[FULL_PATH_SIZE], temporary[FULL_PATH_SIZE];
    store->rootBackupAbsent = false;
    release_patch(store);
    store->originalCheck = checkDone;
    if (store->previous) {
        (void)VFSFileClose(store->previous);
        store->previous = vfsInvalidFileRef;
    }
    if (store->file) {
        (void)VFSFileClose(store->file);
        store->file = vfsInvalidFileRef;
    }
    if (store->volume && store->path[0] && store->stageStarted) {
        Err error = errNone;
        full_path(store, final, store->path);
        sibling_path(temporary, final, TEMP_NAME);
        if (store->ownsTemporary) error = remove_owned(store->volume, temporary);
        if (error == errNone) (void)clear_journal(store);
    }
    store->path[0] = 0;
    store->stageStarted = false;
    store->ownsTemporary = false;
}

void storage_close(PalmStorage *store)
{
    if (store->patch) drain_patch(store);
    storage_cache_catalog(store, false);
    storage_file_abort(store);
    /* Never drop the downgrade guard on ambiguous writes or card removal.
     * A failed cleanup is safe to retry at the next open. */
    if (store->volume && store->journal == journalClean) {
        Char guard[INTERNAL_PATH_SIZE];
        full_path(store, guard, JOURNAL_B);
        (void)remove_owned(store->volume, guard);
    }
    storage_spool_close(store);
    palm_sha256_close(&store->nativeHash);
    storage_init(store);
}

const Char *storage_error_text(StorageResult result)
{
    switch (result) {
    case storageOk: return "Ready";
    case storageChecking: return "Checking existing file";
    case storageUnchanged: return "Already downloaded";
    case storageConflict: return "Existing file or card conflict";
    case storageOverlap: return "This folder overlaps a PalmSyncthing destination.";
    case storageParentMissing: return "Create the parent folder first.";
    case storageUnsafePath: return "Unsupported SD path or size";
    case storageNoCard: return "Select or reinsert the paired SD card";
    case storageFull: return "SD card is full";
    case storageRecoveryNeeded: return "SD update needs recovery. Stop and reinsert the card.";
    default: return "SD read or write failed";
    }
}
