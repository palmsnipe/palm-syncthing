#include "bep.h"

#include <string.h>

#define HELLO_MAGIC UINT32_C(0x2ea7d90b)

enum {
    MSG_CLUSTER, MSG_INDEX, MSG_INDEX_UPDATE, MSG_REQUEST, MSG_RESPONSE,
    MSG_PROGRESS, MSG_PING, MSG_CLOSE
};

enum { HELLO_MAGIC_PREFIX, HELLO_LENGTH, HEADER_LENGTH, MESSAGE_LENGTH,
       PROTOBUF, CLOSED };
enum { S_HELLO, S_HEADER, S_CLUSTER, S_FOLDER, S_DEVICE, S_INDEX,
       S_FILE, S_BLOCK, S_RESPONSE, S_REQUEST, S_PING, S_CLOSE, S_PROGRESS };
enum { KEY, VALUE, LENGTH, BYTES };
enum { SKIP, HELLO_NAME, FOLDER_ID, DEVICE_ID, INDEX_FOLDER, FILE_NAME, BLOCK_HASH,
       RESPONSE_DATA, CLOSE_REASON };

static BepStatus fail(BepParser *p, BepStatus status)
{
    return p->status = status;
}

static BepStatus emit(BepParser *p, BepEvent kind, const void *payload,
                      uint16_t length)
{
    if (p->sink && p->sink(p->context, kind, payload, length))
        return fail(p, BEP_STOPPED);
    return BEP_OK;
}

static BepScope *scope(BepParser *p)
{
    return &p->scopes[p->depth - 1];
}

static void consume(BepParser *p, uint16_t bytes)
{
    uint8_t i;
    for (i = 0; i < p->depth; ++i)
        p->scopes[i].remaining -= bytes;
}

static void reset_varint(BepParser *p)
{
    p->varint = 0;
    p->shift = 0;
}

static void prefix(BepParser *p, uint8_t state)
{
    p->state = state;
    p->prefix = 0;
    p->count = 0;
}

static BepStatus push(BepParser *p, uint8_t kind, uint32_t length)
{
    if (p->depth >= sizeof(p->scopes) / sizeof(p->scopes[0]))
        return fail(p, BEP_BAD_MESSAGE);
    p->state = PROTOBUF;
    p->scopes[p->depth].kind = kind;
    p->scopes[p->depth].remaining = length;
    ++p->depth;
    p->step = KEY;
    reset_varint(p);
    return BEP_OK;
}

static BepStatus end_scope(BepParser *p)
{
    uint8_t kind = scope(p)->kind;
    BepCluster *item = &p->message.cluster.folder;
    BepCluster *cluster = &p->message.cluster.result;
    --p->depth;

    switch (kind) {
    case S_HELLO:
        prefix(p, HEADER_LENGTH);
        return emit(p, BEP_HELLO, &p->message.hello, sizeof(BepHello));
    case S_HEADER:
        if (p->compression != 0)
            return fail(p, BEP_COMPRESSED);
        if (p->type > MSG_CLOSE)
            return fail(p, BEP_BAD_MESSAGE);
        prefix(p, MESSAGE_LENGTH);
        break;
    case S_CLUSTER:
        prefix(p, HEADER_LENGTH);
        return emit(p, BEP_CLUSTER, cluster, sizeof(*cluster));
    case S_FOLDER:
        if (p->message.cluster.folder_valid &&
            strcmp(p->message.cluster.folder_id, p->folder) == 0) {
            uint8_t secondary = cluster->secondary;
            if (cluster->found)
                return fail(p, BEP_BAD_MESSAGE);
            *cluster = *item;
            cluster->found = 1;
            cluster->secondary = secondary;
        }
        break;
    case S_DEVICE:
        if (p->message.cluster.device_id_valid) {
            const uint8_t *id = p->message.cluster.device_id;
            if (memcmp(id, p->local_id, BEP_ID_SIZE) == 0) {
                if (item->has_local)
                    return fail(p, BEP_BAD_MESSAGE);
                item->has_local = 1;
                item->encrypted |= p->message.cluster.device_encrypted;
            }
            if (memcmp(id, p->peer_id, BEP_ID_SIZE) == 0) {
                if (item->has_peer)
                    return fail(p, BEP_BAD_MESSAGE);
                item->has_peer = 1;
                item->encrypted |= p->message.cluster.device_encrypted;
                item->max_sequence = p->message.cluster.device_max_sequence;
                item->index_id = p->message.cluster.device_index_id;
            }
        }
        break;
    case S_INDEX:
        prefix(p, HEADER_LENGTH);
        return emit(p, BEP_INDEX_END, &p->message.index.index,
                    sizeof(BepIndex));
    case S_FILE:
        if (!p->message.index.file.block_size)
            p->message.index.file.block_size = BEP_BLOCK_MIN;
        return emit(p, BEP_FILE_END, &p->message.index.file, sizeof(BepFile));
    case S_BLOCK:
        return emit(p, BEP_BLOCK, &p->message.index.block, sizeof(BepBlock));
    case S_RESPONSE:
        prefix(p, HEADER_LENGTH);
        return emit(p, BEP_RESPONSE_END, &p->message.response, sizeof(BepResponse));
    case S_REQUEST:
        prefix(p, HEADER_LENGTH);
        return emit(p, BEP_REQUEST, &p->message.request, sizeof(BepIncomingRequest));
    case S_PING:
        prefix(p, HEADER_LENGTH);
        return emit(p, BEP_PING, 0, 0);
    case S_CLOSE:
        prefix(p, CLOSED);
        return emit(p, BEP_CLOSE, &p->message.close, sizeof(BepClose));
    case S_PROGRESS:
        prefix(p, HEADER_LENGTH);
        break;
    }
    return BEP_OK;
}

static BepStatus drain_scopes(BepParser *p)
{
    while (p->depth && scope(p)->remaining == 0) {
        if (p->step != KEY || p->shift != 0)
            return fail(p, BEP_BAD_MESSAGE);
        if (end_scope(p) != BEP_OK)
            break;
    }
    return p->status;
}

static BepStatus begin_message(BepParser *p, uint32_t length)
{
    uint8_t kind;
    memset(&p->message, 0, sizeof(p->message));
    switch (p->type) {
    case MSG_CLUSTER: kind = S_CLUSTER; break;
    case MSG_INDEX:
    case MSG_INDEX_UPDATE:
        kind = S_INDEX;
        p->message.index.index.update = p->type == MSG_INDEX_UPDATE;
        if (emit(p, BEP_INDEX_BEGIN, 0, 0) != BEP_OK)
            return p->status;
        break;
    case MSG_REQUEST: kind = S_REQUEST; break;
    case MSG_RESPONSE:
        kind = S_RESPONSE;
        p->response_seen = 0;
        if (emit(p, BEP_RESPONSE_BEGIN, 0, 0) != BEP_OK)
            return p->status;
        break;
    case MSG_PROGRESS: kind = S_PROGRESS; break;
    case MSG_PING: kind = S_PING; break;
    default: kind = S_CLOSE; break;
    }
    return push(p, kind, length);
}

static BepStatus read_prefix(BepParser *p, uint8_t byte)
{
    uint8_t width = p->state == HELLO_MAGIC_PREFIX ||
                    p->state == MESSAGE_LENGTH ? 4 : 2;
    if (p->state == CLOSED)
        return fail(p, BEP_BAD_MESSAGE);
    p->prefix = (p->prefix << 8) | byte;
    if (++p->count < width)
        return BEP_OK;

    switch (p->state) {
    case HELLO_MAGIC_PREFIX:
        if (p->prefix != HELLO_MAGIC)
            return fail(p, BEP_BAD_MESSAGE);
        prefix(p, HELLO_LENGTH);
        return BEP_OK;
    case HELLO_LENGTH:
        if (p->prefix > INT16_MAX)
            return fail(p, BEP_BAD_MESSAGE);
        memset(&p->message.hello, 0, sizeof(BepHello));
        return push(p, S_HELLO, p->prefix);
    case HEADER_LENGTH:
        if (p->prefix > INT16_MAX)
            return fail(p, BEP_BAD_MESSAGE);
        p->type = 0;
        p->compression = 0;
        return push(p, S_HEADER, p->prefix);
    case MESSAGE_LENGTH:
        if (p->prefix > BEP_FRAME_MAX ||
            (p->type == MSG_RESPONSE && p->prefix > BEP_BLOCK_MAX + 256))
            return fail(p, BEP_BAD_MESSAGE);
        return begin_message(p, p->prefix);
    default:
        return fail(p, BEP_BAD_MESSAGE);
    }
}

static BepStatus read_number(BepParser *p, uint64_t value)
{
    uint32_t field = p->field;
    switch (scope(p)->kind) {
    case S_HEADER:
        if ((field == 1 || field == 2) && value > INT32_MAX)
            return fail(p, BEP_BAD_MESSAGE);
        if (field == 1)
            p->type = (uint32_t)value;
        else if (field == 2)
            p->compression = (uint32_t)value;
        break;
    case S_CLUSTER:
        if (field == 2)
            p->message.cluster.result.secondary = value != 0;
        break;
    case S_FOLDER:
        if (field == 3 && value == 3)
            p->message.cluster.folder.encrypted = 1;
        if (field == 7)
            p->message.cluster.folder.paused = value != 0;
        break;
    case S_DEVICE:
        if (field == 6) {
            if (value > INT64_MAX)
                return fail(p, BEP_BAD_MESSAGE);
            p->message.cluster.device_max_sequence = value;
        } else if (field == 8) {
            p->message.cluster.device_index_id = value;
        }
        break;
    case S_INDEX:
        if ((field == 3 || field == 4) && value > INT64_MAX)
            return fail(p, BEP_BAD_MESSAGE);
        if (field == 3)
            p->message.index.index.last_sequence = value;
        else if (field == 4 && p->message.index.index.update)
            p->message.index.index.prev_sequence = value;
        break;
    case S_FILE:
        if (((field == 3 || field == 10) && value > INT64_MAX) ||
            ((field == 2 || field == 13) && value > INT32_MAX))
            return fail(p, BEP_BAD_MESSAGE);
        switch (field) {
        case 2: p->message.index.file.type = (uint32_t)value; break;
        case 3: p->message.index.file.size = value; break;
        case 6: p->message.index.file.deleted = value != 0; break;
        case 7: p->message.index.file.invalid = value != 0; break;
        case 10: p->message.index.file.sequence = value; break;
        case 13: p->message.index.file.block_size = (uint32_t)value; break;
        }
        break;
    case S_BLOCK:
        if ((field == 1 && value > INT64_MAX) ||
            (field == 2 && value > INT32_MAX))
            return fail(p, BEP_BAD_MESSAGE);
        if (field == 1)
            p->message.index.block.offset = value;
        else if (field == 2)
            p->message.index.block.size = (uint32_t)value;
        break;
    case S_RESPONSE:
        if ((field == 1 || field == 3) && value > INT32_MAX)
            return fail(p, BEP_BAD_MESSAGE);
        if (field == 1)
            p->message.response.id = (uint32_t)value;
        else if (field == 3)
            p->message.response.code = (uint32_t)value;
        break;
    case S_REQUEST:
        if (field == 1) {
            if (value > INT32_MAX)
                return fail(p, BEP_BAD_MESSAGE);
            p->message.request.id = (uint32_t)value;
        }
        break;
    }
    return BEP_OK;
}

static BepStatus begin_bytes(BepParser *p, uint8_t kind, uint32_t length)
{
    if (length > scope(p)->remaining)
        return fail(p, BEP_BAD_MESSAGE);
    p->step = length ? BYTES : KEY;
    p->bytes_left = length;
    p->bytes_used = 0;
    p->bytes_kind = kind;
    return BEP_OK;
}

static uint8_t string_kind(char *output, uint8_t *valid, uint32_t length,
                           uint16_t maximum, uint8_t kind)
{
    output[0] = '\0';
    *valid = length != 0 && length <= maximum;
    return *valid ? kind : SKIP;
}

static BepStatus read_length(BepParser *p, uint64_t value)
{
    uint32_t length;
    uint8_t kind = SKIP;

    if (value > scope(p)->remaining)
        return fail(p, BEP_BAD_MESSAGE);
    length = (uint32_t)value;
    switch (scope(p)->kind) {
    case S_HELLO:
        if (p->field == 1) {
            p->message.hello.name[0] = '\0';
            if (length && length <= BEP_DEVICE_NAME_MAX)
                kind = HELLO_NAME;
        }
        break;
    case S_CLUSTER:
        if (p->field == 1) {
            memset(&p->message.cluster.folder, 0, sizeof(BepCluster));
            p->message.cluster.folder_valid = 0;
            return push(p, S_FOLDER, length);
        }
        break;
    case S_FOLDER:
        if (p->field == 1)
            kind = string_kind(p->message.cluster.folder_id,
                               &p->message.cluster.folder_valid, length,
                               BEP_FOLDER_MAX, FOLDER_ID);
        else if (p->field == 16) {
            p->message.cluster.device_id_valid = 0;
            p->message.cluster.device_encrypted = 0;
            p->message.cluster.device_index_id = 0;
            p->message.cluster.device_max_sequence = 0;
            return push(p, S_DEVICE, length);
        }
        break;
    case S_DEVICE:
        if (p->field == 1) {
            p->message.cluster.device_id_valid = length == BEP_ID_SIZE;
            if (p->message.cluster.device_id_valid)
                kind = DEVICE_ID;
        } else if (p->field == 10) {
            p->message.cluster.device_encrypted = length != 0;
        }
        break;
    case S_INDEX:
        if (p->field == 1) {
            if (p->message.index.index.folder_seen) return fail(p, BEP_BAD_MESSAGE);
            p->message.index.index.folder_seen = 1;
            kind = string_kind(p->message.index.index.folder,
                               &p->message.index.index.folder_valid, length,
                               BEP_FOLDER_MAX, INDEX_FOLDER);
        } else if (p->field == 2) {
            memset(&p->message.index.file, 0, sizeof(BepFile));
            if (emit(p, BEP_FILE_BEGIN, &p->message.index.index, sizeof(BepIndex)) != BEP_OK)
                return p->status;
            return push(p, S_FILE, length);
        }
        break;
    case S_FILE:
        if (p->field == 1)
            kind = string_kind(p->message.index.file.name,
                               &p->message.index.file.name_valid, length,
                               BEP_PATH_MAX, FILE_NAME);
        else if (p->field == 16) {
            memset(&p->message.index.block, 0, sizeof(BepBlock));
            return push(p, S_BLOCK, length);
        } else if (p->field == 19) {
            p->message.index.file.encrypted = length != 0;
        }
        break;
    case S_BLOCK:
        if (p->field == 3) {
            p->message.index.block.hash_valid = length == BEP_HASH_SIZE;
            if (p->message.index.block.hash_valid)
                kind = BLOCK_HASH;
        }
        break;
    case S_RESPONSE:
        if (p->field == 2) {
            if (p->response_seen || length > BEP_BLOCK_MAX)
                return fail(p, BEP_BAD_MESSAGE);
            p->response_seen = 1;
            p->message.response.data_size = length;
            kind = RESPONSE_DATA;
        }
        break;
    case S_CLOSE:
        if (p->field == 1) {
            p->message.close.reason[0] = '\0';
            if (length > 0 && length <= BEP_CLOSE_MAX)
                kind = CLOSE_REASON;
        }
        break;
    }
    return begin_bytes(p, kind, length);
}

/* A known tag has only one valid representation. Skipping a mismatched
 * variant would silently substitute a default for a meaningful field. */
static uint8_t expected_wire(uint8_t kind, uint32_t field)
{
    switch (kind) {
    case S_HELLO:
        if (field <= 3) return 2;
        if (field <= 5) return 0;
        break;
    case S_HEADER:
        if (field <= 2) return 0;
        break;
    case S_CLUSTER:
        if (field == 1) return 2;
        if (field == 2) return 0;
        break;
    case S_FOLDER:
        if (field == 1 || field == 16) return 2;
        if (field == 3 || field == 7) return 0;
        break;
    case S_DEVICE:
        if (field == 1 || field == 10) return 2;
        if (field == 6 || field == 8) return 0;
        break;
    case S_INDEX:
        if (field <= 2) return 2;
        if (field <= 4) return 0;
        break;
    case S_FILE:
        if (field == 1 || field == 16 || field == 19) return 2;
        if (field == 2 || field == 3 || field == 6 || field == 7 ||
            field == 10 || field == 13) return 0;
        break;
    case S_BLOCK:
        if (field <= 2) return 0;
        if (field == 3) return 2;
        break;
    case S_RESPONSE:
        if (field == 1 || field == 3) return 0;
        if (field == 2) return 2;
        break;
    case S_REQUEST:
        if (field == 1) return 0;
        break;
    case S_CLOSE:
        if (field == 1) return 2;
        break;
    }
    return 255;
}

static BepStatus read_key(BepParser *p, uint64_t value)
{
    uint8_t wire = (uint8_t)(value & 7);
    uint8_t expected;
    if (value > UINT32_MAX || (value >> 3) == 0)
        return fail(p, BEP_BAD_MESSAGE);
    p->field = (uint32_t)value >> 3;
    expected = expected_wire(scope(p)->kind, p->field);
    if (expected != 255 && expected != wire)
        return fail(p, BEP_BAD_MESSAGE);
    switch (wire) {
    case 0: p->step = VALUE; return BEP_OK;
    case 1: return begin_bytes(p, SKIP, 8);
    case 2: p->step = LENGTH; return BEP_OK;
    case 5: return begin_bytes(p, SKIP, 4);
    default: return fail(p, BEP_BAD_MESSAGE);
    }
}

static BepStatus read_varint_byte(BepParser *p, uint8_t byte)
{
    uint64_t value;
    uint8_t step;
    if (p->shift == 63 && byte > 1)
        return fail(p, BEP_BAD_MESSAGE);
    p->varint |= (uint64_t)(byte & 0x7f) << p->shift;
    if (byte & 0x80) {
        p->shift += 7;
        return BEP_OK;
    }
    value = p->varint;
    reset_varint(p);
    step = p->step;
    p->step = KEY;
    if (step == KEY)
        return read_key(p, value);
    if (step == LENGTH)
        return read_length(p, value);
    return read_number(p, value);
}

static void copy_string(char *output, uint8_t *valid, uint32_t offset,
                        const uint8_t *input, uint16_t length)
{
    uint16_t i;
    if (valid) {
        for (i = 0; i < length; ++i) {
            if (input[i] == 0) {
                *valid = 0;
                break;
            }
        }
    }
    memcpy(output + offset, input, length);
    output[offset + length] = '\0';
}

static BepStatus read_bytes(BepParser *p, const uint8_t *input, uint16_t length)
{
    uint32_t offset = p->bytes_used;
    p->bytes_used += length;
    p->bytes_left -= length;
    if (!p->bytes_left)
        p->step = KEY;
    switch (p->bytes_kind) {
    case HELLO_NAME:
        for (uint16_t i = 0; i < length; ++i) {
            uint8_t ch = input[i];
            p->message.hello.name[offset + i] = ch >= 32 && ch <= 126 ? (char)ch : '?';
        }
        p->message.hello.name[offset + length] = '\0';
        break;
    case FOLDER_ID:
        copy_string(p->message.cluster.folder_id, &p->message.cluster.folder_valid,
                    offset, input, length);
        break;
    case DEVICE_ID:
        memcpy(p->message.cluster.device_id + offset, input, length);
        break;
    case INDEX_FOLDER:
        copy_string(p->message.index.index.folder, &p->message.index.index.folder_valid,
                    offset, input, length);
        break;
    case FILE_NAME:
        copy_string(p->message.index.file.name, &p->message.index.file.name_valid,
                    offset, input, length);
        break;
    case BLOCK_HASH:
        memcpy(p->message.index.block.hash + offset, input, length);
        break;
    case RESPONSE_DATA:
        return emit(p, BEP_RESPONSE_DATA, input, length);
    case CLOSE_REASON:
        copy_string(p->message.close.reason, 0, offset, input, length);
        break;
    }
    return BEP_OK;
}

void bep_parser_init(BepParser *p, const char *folder,
                     const uint8_t local_id[BEP_ID_SIZE],
                     const uint8_t peer_id[BEP_ID_SIZE], BepSink sink,
                     void *context)
{
    memset(p, 0, sizeof(*p));
    p->sink = sink;
    p->context = context;
    if (!folder || !*folder || strlen(folder) > BEP_FOLDER_MAX || !local_id ||
        !peer_id || memcmp(local_id, peer_id, BEP_ID_SIZE) == 0) {
        fail(p, BEP_BAD_MESSAGE);
        return;
    }
    memcpy(p->folder, folder, strlen(folder) + 1);
    memcpy(p->local_id, local_id, BEP_ID_SIZE);
    memcpy(p->peer_id, peer_id, BEP_ID_SIZE);
    prefix(p, HELLO_MAGIC_PREFIX);
}

BepStatus bep_parser_feed(BepParser *p, const void *bytes, uint16_t length)
{
    const uint8_t *input = bytes;
    if (!input && length)
        return fail(p, BEP_BAD_MESSAGE);
    while (length && p->status == BEP_OK) {
        uint16_t consumed = 1;
        if (p->state != PROTOBUF) {
            read_prefix(p, *input);
        } else if (p->step == BYTES) {
            consumed = length;
            if (p->bytes_left < consumed)
                consumed = (uint16_t)p->bytes_left;
            consume(p, consumed);
            read_bytes(p, input, consumed);
        } else {
            consume(p, 1);
            read_varint_byte(p, *input);
        }
        if (p->status == BEP_OK)
            drain_scopes(p);
        input += consumed;
        length -= consumed;
    }
    return p->status;
}

BepStatus bep_parser_finish(const BepParser *p)
{
    if (p->status != BEP_OK)
        return p->status;
    if ((!p->count && p->state == HEADER_LENGTH) || p->state == CLOSED)
        return BEP_OK;
    return BEP_TRUNCATED;
}

typedef struct {
    uint8_t *output;
    uint16_t capacity;
    uint16_t used;
    uint8_t failed;
} Writer;

static void put(Writer *w, const void *bytes, uint16_t length)
{
    if (w->failed)
        return;
    if (length > w->capacity - w->used) {
        w->failed = 1;
        return;
    }
    if (length)
        memcpy(w->output + w->used, bytes, length);
    w->used += length;
}

static void put_varint(Writer *w, uint64_t value)
{
    uint8_t buffer[10];
    uint8_t count = 0;
    while (value > 127) {
        buffer[count++] = (uint8_t)(value & 127) | 128;
        value >>= 7;
    }
    buffer[count++] = (uint8_t)value;
    put(w, buffer, count);
}

static void put_number(Writer *w, uint16_t field, uint64_t value)
{
    if (!value)
        return;
    put_varint(w, (uint64_t)field << 3);
    put_varint(w, value);
}

static void put_length(Writer *w, uint16_t field, uint16_t length)
{
    put_varint(w, ((uint64_t)field << 3) | 2);
    put_varint(w, length);
}

static void put_data(Writer *w, uint16_t field, const void *data, uint16_t length)
{
    put_length(w, field, length);
    put(w, data, length);
}

static uint16_t checked_length(const char *value, uint16_t maximum)
{
    size_t length = value ? strlen(value) : 0;
    return length <= maximum ? (uint16_t)length : 0;
}

static Writer begin_frame(void *output, uint16_t capacity, uint8_t type)
{
    Writer w = { output, capacity, 0, output == 0 };
    const uint8_t empty_header[6] = {0};
    uint8_t typed_header[8] = {0, 2, 8, type, 0, 0, 0, 0};
    if (type == MSG_CLUSTER)
        put(&w, empty_header, sizeof(empty_header));
    else
        put(&w, typed_header, sizeof(typed_header));
    return w;
}

static uint16_t end_frame(Writer *w)
{
    uint16_t header_size;
    uint16_t body_size;
    uint8_t *length;
    if (w->failed)
        return 0;
    header_size = (uint16_t)(6 + w->output[1]);
    body_size = w->used - header_size;
    length = w->output + header_size - 4;
    length[2] = (uint8_t)(body_size >> 8);
    length[3] = (uint8_t)body_size;
    return w->used;
}

uint16_t bep_encode_hello(void *output, uint16_t capacity, const char *device,
                          const char *version, int64_t timestamp)
{
    Writer w = { output, capacity, 0, output == 0 };
    const uint8_t magic[6] = {0x2e, 0xa7, 0xd9, 0x0b, 0, 0};
    uint16_t device_len = checked_length(device, 127);
    uint16_t version_len = checked_length(version, 127);
    uint16_t body_size;
    if (!device_len || !version_len || !timestamp)
        return 0;

    put(&w, magic, sizeof(magic));
    put_data(&w, 1, device, device_len);
    put_data(&w, 2, "PalmSyncthing", sizeof("PalmSyncthing") - 1);
    put_data(&w, 3, version, version_len);
    put_number(&w, 4, 1);
    put_number(&w, 5, (uint64_t)timestamp);
    if (w.failed)
        return 0;
    body_size = w.used - sizeof(magic);
    w.output[4] = (uint8_t)(body_size >> 8);
    w.output[5] = (uint8_t)body_size;
    return w.used;
}

uint16_t bep_encode_cluster(void *output, uint16_t capacity, const char *folder,
                            const uint8_t local_id[BEP_ID_SIZE],
                            const uint8_t peer_id[BEP_ID_SIZE])
{
    Writer w;
    uint16_t length = checked_length(folder, BEP_FOLDER_MAX);
    /* Device ID and COMPRESSION_NEVER field, each under a 2-byte tag and
     * one-byte length for the enclosing device field. */
    enum { DEVICE_LENGTH = 2 + BEP_ID_SIZE + 2 };
    const uint16_t folder_body = 2 + length + 2 + 2 * (3 + DEVICE_LENGTH);
    if (!length || !local_id || !peer_id)
        return 0;

    w = begin_frame(output, capacity, MSG_CLUSTER);
    put_length(&w, 1, folder_body);
    put_data(&w, 1, folder, length);
    put_number(&w, 3, 2); /* FOLDER_TYPE_RECEIVE_ONLY */
    put_length(&w, 16, DEVICE_LENGTH);
    put_data(&w, 1, local_id, BEP_ID_SIZE);
    put_number(&w, 4, 1); /* COMPRESSION_NEVER */
    put_length(&w, 16, DEVICE_LENGTH);
    put_data(&w, 1, peer_id, BEP_ID_SIZE);
    put_number(&w, 4, 1);
    return end_frame(&w);
}

uint16_t bep_encode_empty_index(void *output, uint16_t capacity, const char *folder)
{
    uint16_t length = checked_length(folder, BEP_FOLDER_MAX);
    Writer w;
    if (!length)
        return 0;
    w = begin_frame(output, capacity, MSG_INDEX);
    put_data(&w, 1, folder, length);
    return end_frame(&w);
}

uint16_t bep_encode_request(void *output, uint16_t capacity, uint32_t id,
                            const char *folder, const char *name,
                            uint32_t block_number, const BepBlock *block)
{
    Writer w;
    uint16_t folder_len = checked_length(folder, BEP_FOLDER_MAX);
    uint16_t name_len = checked_length(name, BEP_PATH_MAX);
    if (!folder_len || !name_len || id > INT32_MAX || block_number > INT32_MAX ||
        !block || !block->hash_valid || !block->size || block->size > BEP_BLOCK_MAX ||
        block->offset > INT64_MAX)
        return 0;
    w = begin_frame(output, capacity, MSG_REQUEST);
    put_number(&w, 1, id);
    put_data(&w, 2, folder, folder_len);
    put_data(&w, 3, name, name_len);
    put_number(&w, 4, block->offset);
    put_number(&w, 5, block->size);
    put_data(&w, 6, block->hash, BEP_HASH_SIZE);
    put_number(&w, 9, block_number);
    return end_frame(&w);
}

uint16_t bep_encode_error(void *output, uint16_t capacity,
                          uint32_t id, uint32_t code)
{
    Writer w;
    if (id > INT32_MAX || !code || code > BEP_RESPONSE_INVALID)
        return 0;
    w = begin_frame(output, capacity, MSG_RESPONSE);
    put_number(&w, 1, id);
    put_number(&w, 3, code);
    return end_frame(&w);
}

uint16_t bep_encode_ping(void *output, uint16_t capacity)
{
    Writer w = begin_frame(output, capacity, MSG_PING);
    return end_frame(&w);
}

uint16_t bep_encode_close(void *output, uint16_t capacity, const char *reason)
{
    Writer w;
    uint16_t length = checked_length(reason, BEP_CLOSE_MAX);
    if (reason && *reason && !length)
        return 0;
    w = begin_frame(output, capacity, MSG_CLOSE);
    if (length)
        put_data(&w, 1, reason, length);
    return end_frame(&w);
}
