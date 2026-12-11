#ifndef PALMSYNCTHING_BEP_H
#define PALMSYNCTHING_BEP_H

#include <stdint.h>

#define BEP_PATH_MAX 191
#define BEP_FOLDER_MAX 127
#define BEP_FOLDER_LABEL_MAX 63
#define BEP_CLOSE_MAX 127
#define BEP_DEVICE_NAME_MAX 63
#define BEP_ID_SIZE 32
#define BEP_HASH_SIZE 32
#define BEP_VERSION_MAX 128
#define BEP_INDEX_BLOCK_BYTES 54
#define BEP_BLOCK_MIN UINT32_C(131072)
#define BEP_BLOCK_MAX UINT32_C(16777216)
#define BEP_FRAME_MAX UINT32_C(500000000)
#define BEP_TX_CAPACITY 512
#define BEP_LZ4_CHUNK UINT32_C(16384)
#define BEP_LZ4_CHUNKS 4

typedef enum {
    BEP_OK = 0,
    BEP_BAD_MESSAGE,
    BEP_COMPRESSED,
    BEP_STOPPED,
    BEP_TRUNCATED,
    BEP_NO_MEMORY
} BepStatus;

typedef enum {
    BEP_HELLO,
    BEP_CLUSTER_FOLDER,
    BEP_CLUSTER,
    BEP_INDEX_BEGIN,
    BEP_FILE_BEGIN,
    BEP_BLOCK,
    BEP_FILE_END,
    BEP_INDEX_END,
    BEP_RESPONSE_BEGIN,
    BEP_RESPONSE_DATA,
    BEP_RESPONSE_END,
    BEP_REQUEST,
    BEP_PING,
    BEP_CLOSE
} BepEvent;

enum { BEP_REGULAR = 0, BEP_DIRECTORY = 1 };
enum { BEP_RESPONSE_OK = 0, BEP_RESPONSE_GENERIC = 1,
       BEP_RESPONSE_NO_FILE = 2, BEP_RESPONSE_INVALID = 3 };

typedef struct { char name[BEP_DEVICE_NAME_MAX + 1]; } BepHello;

typedef struct {
    uint64_t max_sequence;
    uint64_t index_id;
    uint8_t has_local;
    uint8_t has_peer;
    uint8_t paused;
    uint8_t encrypted;
    char label[BEP_FOLDER_LABEL_MAX + 1];
} BepClusterFolder;

typedef struct {
    char id[BEP_FOLDER_MAX + 1];
    BepClusterFolder folder;
} BepSharedFolder;

typedef struct { uint8_t secondary; } BepCluster;

typedef struct {
    uint64_t last_sequence;
    uint64_t prev_sequence;
    char folder[BEP_FOLDER_MAX + 1];
    uint8_t folder_valid;
    uint8_t folder_seen;
    uint8_t update;
} BepIndex;

typedef struct {
    uint64_t size;
    uint64_t sequence, modified_s, modified_by;
    uint32_t modified_ns;
    uint32_t type;
    uint32_t block_size;
    char name[BEP_PATH_MAX + 1];
    uint8_t name_valid;
    uint8_t deleted;
    uint8_t invalid;
    uint8_t encrypted;
    uint8_t version_len;
    uint8_t version[BEP_VERSION_MAX]; /* Raw protobuf Vector payload. */
} BepFile;

typedef struct {
    uint64_t offset;
    uint32_t size;
    uint8_t hash[BEP_HASH_SIZE];
    uint8_t hash_valid;
} BepBlock;

typedef struct {
    uint32_t id;
    uint32_t code;
    uint32_t data_size;
} BepResponse;

typedef struct {
    uint64_t offset;
    uint32_t id, size, block_no;
    char folder[BEP_FOLDER_MAX + 1];
    char name[BEP_PATH_MAX + 1];
    uint8_t hash[BEP_HASH_SIZE];
    uint8_t folder_valid, name_valid, hash_valid, from_temporary;
} BepIncomingRequest;
typedef struct { char reason[BEP_CLOSE_MAX + 1]; } BepClose;

typedef enum {
    BEP_VERSION_INVALID,
    BEP_VERSION_EQUAL,
    BEP_VERSION_OLDER,
    BEP_VERSION_NEWER,
    BEP_VERSION_CONCURRENT
} BepVersionOrder;

BepVersionOrder bep_version_compare(const BepFile *left, const BepFile *right);
/* Advance a single device's counter while preserving the other counters.
 * Return false if the vector is malformed or the new encoding cannot fit. */
int bep_version_advance(BepFile *file, const uint8_t device[BEP_ID_SIZE], uint64_t unix_time);

/* Data is borrowed for the duration of the callback. FILE_BEGIN carries the
 * current BepIndex. Other BEGIN events and PING have no payload. RESPONSE_DATA
 * points into the input or the decompression history. Wait for the matching
 * END event to validate the enclosing frame before committing file changes. */
typedef int (*BepSink)(void *context, BepEvent event, const void *data,
                       uint16_t length);

/* Return BEP_LZ4_CHUNK bytes for the requested history slot. Each slot is
 * allocated at most once per parser and released by the caller. */
typedef uint8_t *(*BepAllocHistory)(void *context, uint16_t slot);

typedef struct {
    uint32_t remaining;
    uint8_t kind;
} BepScope;

/* Allocate with application state. */
typedef struct {
    /* A Request callback can set pause to yield after its complete frame.
     * Feed the borrowed pending bytes again before reusing the input buffer. */
    const uint8_t *pending;
    uint16_t pending_length;
    uint8_t pause;
    /* Remaining fields are private to the codec. */
    BepSink sink;
    void *context;
    BepStatus status;
    BepAllocHistory alloc_history;
    uint8_t *history[BEP_LZ4_CHUNKS];
    uint32_t lz4_input, lz4_size, lz4_written, lz4_length;
    uint16_t lz4_offset;
    uint8_t lz4_step, lz4_token;
    uint32_t prefix;
    uint32_t type;
    uint32_t compression;
    uint32_t field;
    uint32_t bytes_left;
    uint32_t bytes_used;
    uint64_t varint;
    uint8_t state, count, shift, depth, step, bytes_kind, response_seen;
    BepScope scopes[3];
    uint8_t local_id[BEP_ID_SIZE];
    uint8_t peer_id[BEP_ID_SIZE];
    union {
        BepHello hello;
        struct {
            BepCluster result;
            BepSharedFolder shared;
            uint64_t device_max_sequence;
            uint64_t device_index_id;
            uint8_t device_id[BEP_ID_SIZE];
            uint8_t device_id_valid;
            uint8_t device_encrypted;
            uint8_t folder_valid;
        } cluster;
        struct { BepIndex index; BepFile file; BepBlock block; } index;
        BepResponse response;
        BepIncomingRequest request;
        BepClose close;
    } message;
} BepParser;

void bep_parser_init(BepParser *parser,
                     const uint8_t local_id[BEP_ID_SIZE],
                     const uint8_t peer_id[BEP_ID_SIZE], BepSink sink,
                     void *context, BepAllocHistory alloc_history);
BepStatus bep_parser_feed(BepParser *parser, const void *bytes, uint16_t length);
BepStatus bep_parser_finish(const BepParser *parser);

/* Each encoder writes one complete frame and returns its size, or zero if
 * the input or buffer capacity is invalid. Timestamp is nonzero signed Unix ns. */
uint16_t bep_encode_hello(void *output, uint16_t capacity,
                          const char *device, const char *version,
                          int64_t timestamp);
typedef struct {
    const char *id;
    uint64_t local_id, local_sequence, peer_id, peer_sequence;
} BepClusterEntry;
uint16_t bep_encode_cluster_folders(void *output, uint16_t capacity, const BepClusterEntry *folders,
                            uint16_t count, const uint8_t *local_id, const uint8_t *peer_id);
/* A NULL folder sends an empty Cluster Config. */
uint16_t bep_encode_cluster(void *output, uint16_t capacity, const char *folder,
                            const uint8_t local_id[BEP_ID_SIZE],
                            const uint8_t peer_id[BEP_ID_SIZE]);
uint16_t bep_encode_cluster_delta(void *output, uint16_t capacity, const char *folder,
                            const uint8_t local_id[BEP_ID_SIZE], const uint8_t peer_id[BEP_ID_SIZE],
                            uint64_t index_id, uint64_t sequence);
uint16_t bep_encode_empty_index(void *output, uint16_t capacity,
                                const char *folder);
/* The caller sends exactly size verified payload bytes after this header. */
uint16_t bep_encode_response_header(void *output, uint16_t capacity, uint32_t id, uint32_t size);
/* Append the encoded blocks immediately after the installed-file prefix. */
uint16_t bep_encode_installed(void *output, uint16_t capacity, const char *folder,
                              const BepFile *file, uint32_t block_bytes, uint32_t sequence);
uint16_t bep_encode_index_block(void *output, uint16_t capacity, const BepBlock *block);
uint16_t bep_encode_request(void *output, uint16_t capacity, uint32_t id,
                            const char *folder, const char *name,
                            uint32_t block_number, const BepBlock *block);
uint16_t bep_encode_error(void *output, uint16_t capacity,
                          uint32_t id, uint32_t code);
uint16_t bep_encode_ping(void *output, uint16_t capacity);
uint16_t bep_encode_close(void *output, uint16_t capacity, const char *reason);

#ifdef PALMOS
/* Entry offsets in the independent 68K BEP resource, see bep_vectors.S. */
enum {
    BEP_ENTRY_parser_init = 0, BEP_ENTRY_parser_feed = 4,
    BEP_ENTRY_encode_hello = 8, BEP_ENTRY_encode_cluster_folders = 12,
    BEP_ENTRY_encode_empty_index = 16, BEP_ENTRY_encode_installed = 20,
    BEP_ENTRY_encode_index_block = 24, BEP_ENTRY_encode_request = 28,
    BEP_ENTRY_encode_response_header = 32, BEP_ENTRY_encode_error = 36,
    BEP_ENTRY_encode_ping = 40, BEP_ENTRY_encode_close = 44,
    BEP_ENTRY_version_compare = 48, BEP_ENTRY_version_advance = 52,
    BEP_ENTRY_device_id_format = 56, BEP_ENTRY_device_id_parse = 60,
    BEP_ENTRY_peer_parse_address = 64, BEP_ENTRY_discovery_parse = 68
};
#endif

#endif
