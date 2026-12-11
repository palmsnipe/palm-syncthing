#include "bep.h"

#include <string.h>

#define HELLO_MAGIC UINT32_C(0x2ea7d90b)

enum {
    MSG_CLUSTER, MSG_INDEX, MSG_INDEX_UPDATE, MSG_REQUEST, MSG_RESPONSE,
    MSG_PROGRESS, MSG_PING, MSG_CLOSE
};

enum { HELLO_MAGIC_PREFIX, HELLO_LENGTH, HEADER_LENGTH, MESSAGE_LENGTH,
       LZ4_SIZE, PROTOBUF, CLOSED };
enum { LZ4_NONE, LZ4_TOKEN, LZ4_LITERAL_EXT, LZ4_LITERALS,
       LZ4_OFFSET_LOW, LZ4_OFFSET_HIGH, LZ4_MATCH_EXT };
enum { S_HELLO, S_HEADER, S_CLUSTER, S_FOLDER, S_DEVICE, S_INDEX,
       S_FILE, S_BLOCK, S_RESPONSE, S_REQUEST, S_PING, S_CLOSE, S_PROGRESS };
enum { KEY, VALUE, LENGTH, BYTES };
enum { SKIP, HELLO_NAME, FOLDER_ID, FOLDER_LABEL, DEVICE_ID, INDEX_FOLDER, FILE_NAME, BLOCK_HASH,
       RESPONSE_DATA, CLOSE_REASON, REQUEST_FOLDER, REQUEST_NAME, REQUEST_HASH, FILE_VERSION };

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
    BepClusterFolder *item = &p->message.cluster.shared.folder;
    BepCluster *cluster = &p->message.cluster.result;
    --p->depth;

    switch (kind) {
    case S_HELLO:
        prefix(p, HEADER_LENGTH);
        return emit(p, BEP_HELLO, &p->message.hello, sizeof(BepHello));
    case S_HEADER:
        if (p->compression > 1)
            return fail(p, BEP_COMPRESSED);
        if (p->type > MSG_CLOSE)
            return fail(p, BEP_BAD_MESSAGE);
        prefix(p, MESSAGE_LENGTH);
        break;
    case S_CLUSTER:
        prefix(p, HEADER_LENGTH);
        return emit(p, BEP_CLUSTER, cluster, sizeof(*cluster));
    case S_FOLDER:
        if (!p->message.cluster.folder_valid) break;
        return emit(p, BEP_CLUSTER_FOLDER, &p->message.cluster.shared,
                    sizeof(BepSharedFolder));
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
        /* Do not commit a frame until its LZ4 block ends cleanly. */
        if (p->depth == 1 && p->lz4_step != LZ4_NONE)
            break;
        if (end_scope(p) != BEP_OK)
            break;
    }
    return p->status;
}

static BepStatus begin_message(BepParser *p, uint32_t length)
{
    uint8_t kind;
    switch (p->type) {
    case MSG_CLUSTER:
        memset(&p->message.cluster.result, 0, sizeof(p->message.cluster.result));
        kind = S_CLUSTER;
        break;
    case MSG_INDEX:
    case MSG_INDEX_UPDATE:
        kind = S_INDEX;
        memset(&p->message.index.index, 0, sizeof(BepIndex));
        p->message.index.index.update = p->type == MSG_INDEX_UPDATE;
        if (emit(p, BEP_INDEX_BEGIN, 0, 0) != BEP_OK)
            return p->status;
        break;
    case MSG_REQUEST:
        memset(&p->message.request, 0, sizeof(BepIncomingRequest));
        kind = S_REQUEST;
        break;
    case MSG_RESPONSE:
        kind = S_RESPONSE;
        memset(&p->message.response, 0, sizeof(BepResponse));
        p->response_seen = 0;
        if (emit(p, BEP_RESPONSE_BEGIN, 0, 0) != BEP_OK)
            return p->status;
        break;
    case MSG_PROGRESS: kind = S_PROGRESS; break;
    case MSG_PING: kind = S_PING; break;
    default:
        memset(&p->message.close, 0, sizeof(BepClose));
        kind = S_CLOSE;
        break;
    }
    return push(p, kind, length);
}

static int message_size_valid(const BepParser *p, uint32_t size)
{
    return size <= BEP_FRAME_MAX &&
           (p->type != MSG_RESPONSE || size <= BEP_BLOCK_MAX + 256);
}

static BepStatus read_prefix(BepParser *p, uint8_t byte)
{
    uint8_t width = p->state == HELLO_MAGIC_PREFIX ||
                    (p->state == MESSAGE_LENGTH || p->state == LZ4_SIZE) ? 4 : 2;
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
        if (!message_size_valid(p, p->prefix))
            return fail(p, BEP_BAD_MESSAGE);
        if (!p->compression)
            return begin_message(p, p->prefix);
        if (p->prefix < 5)
            return fail(p, BEP_BAD_MESSAGE);
        p->lz4_input = p->prefix - 4;
        prefix(p, LZ4_SIZE);
        return BEP_OK;
    case LZ4_SIZE:
        if (!message_size_valid(p, p->prefix))
            return fail(p, BEP_BAD_MESSAGE);
        uint16_t chunks = p->prefix <= UINT16_MAX ?
            (uint16_t)((p->prefix + BEP_LZ4_CHUNK - 1) / BEP_LZ4_CHUNK) : BEP_LZ4_CHUNKS;
        for (uint16_t slot = 0; slot < chunks; ++slot) {
            if (!p->history[slot] && p->alloc_history)
                p->history[slot] = p->alloc_history(p->context, slot);
            if (!p->history[slot])
                return fail(p, BEP_NO_MEMORY);
        }
        p->lz4_size = p->prefix;
        p->lz4_written = 0;
        p->lz4_step = LZ4_TOKEN;
        return begin_message(p, p->lz4_size);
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
            p->message.cluster.shared.folder.encrypted = 1;
        if (field == 7)
            p->message.cluster.shared.folder.paused = value != 0;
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
            ((field == 2 || field == 13) && value > INT32_MAX) ||
            (field == 11 && value > UINT32_MAX))
            return fail(p, BEP_BAD_MESSAGE);
        switch (field) {
        case 2: p->message.index.file.type = (uint32_t)value; break;
        case 3: p->message.index.file.size = value; break;
        case 5: p->message.index.file.modified_s = value; break;
        case 11: p->message.index.file.modified_ns = (uint32_t)value; break;
        case 12: p->message.index.file.modified_by = value; break;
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
        if ((field == 4 && value > INT64_MAX) ||
            ((field == 1 || field == 5 || field == 9) && value > INT32_MAX))
            return fail(p, BEP_BAD_MESSAGE);
        switch (field) {
        case 1: p->message.request.id = (uint32_t)value; break;
        case 4: p->message.request.offset = value; break;
        case 5: p->message.request.size = (uint32_t)value; break;
        case 7: p->message.request.from_temporary = value != 0; break;
        case 9: p->message.request.block_no = (uint32_t)value; break;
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
            memset(&p->message.cluster.shared, 0, sizeof(BepSharedFolder));
            p->message.cluster.folder_valid = 0;
            return push(p, S_FOLDER, length);
        }
        break;
    case S_FOLDER:
        if (p->field == 1)
            kind = string_kind(p->message.cluster.shared.id,
                               &p->message.cluster.folder_valid, length,
                               BEP_FOLDER_MAX, FOLDER_ID);
        else if (p->field == 2) {
            p->message.cluster.shared.folder.label[0] = '\0';
            kind = FOLDER_LABEL;
        } else if (p->field == 16) {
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
        else if (p->field == 9) {
            p->message.index.file.version_len = length <= BEP_VERSION_MAX ? (uint8_t)length : 0;
            if (p->message.index.file.version_len) kind = FILE_VERSION;
        } else if (p->field == 16) {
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
    case S_REQUEST:
        if (p->field == 2)
            kind = string_kind(p->message.request.folder, &p->message.request.folder_valid,
                               length, BEP_FOLDER_MAX, REQUEST_FOLDER);
        else if (p->field == 3)
            kind = string_kind(p->message.request.name, &p->message.request.name_valid,
                               length, BEP_PATH_MAX, REQUEST_NAME);
        else if (p->field == 6) {
            p->message.request.hash_valid = length == BEP_HASH_SIZE;
            if (p->message.request.hash_valid) kind = REQUEST_HASH;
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
        if (field <= 2 || field == 16) return 2;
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
        if (field == 1 || field == 9 || field == 16 || field == 19) return 2;
        if ((field >= 2 && field <= 8) || (field >= 10 && field <= 13)) return 0;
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
        if (field == 2 || field == 3 || field == 6) return 2;
        if (field == 1 || field == 4 || field == 5 || field == 7 || field == 9) return 0;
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

/* Charge all bytes of a varint to its enclosing scopes in one pass. Never
 * borrow a continuation byte from the next message or enclosing field. */
static uint16_t read_varint(BepParser *p, const uint8_t *input, uint16_t length)
{
    uint64_t value = p->varint;
    uint8_t shift = p->shift, byte;
    uint16_t used = 0;
    if (length > scope(p)->remaining)
        length = (uint16_t)scope(p)->remaining;
    do {
        byte = input[used++];
        if (shift == 63 && byte > 1) {
            fail(p, BEP_BAD_MESSAGE);
            return used;
        }
        /* Common tags and short values need no 64-bit shift on the 68000. */
        if (shift < 28)
            value |= (uint32_t)(byte & 0x7f) << shift;
        else
            value |= (uint64_t)(byte & 0x7f) << shift;
        shift += 7;
    } while ((byte & 0x80) && used < length);
    consume(p, used);
    if (byte & 0x80) {
        p->varint = value;
        p->shift = shift;
        return used;
    }
    reset_varint(p);
    uint8_t step = p->step;
    p->step = KEY;
    if (step == KEY)
        read_key(p, value);
    else if (step == LENGTH)
        read_length(p, value);
    else
        read_number(p, value);
    return used;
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

static void copy_display_text(char *output, uint32_t offset, const uint8_t *input,
                              uint16_t length, uint16_t maximum)
{
    if (offset >= maximum) return;
    if (length > maximum - offset) length = maximum - offset;
    for (uint16_t i = 0; i < length; ++i) {
        uint8_t ch = input[i];
        output[offset + i] = ch >= 32 && ch <= 126 ? (char)ch : '?';
    }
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
        copy_display_text(p->message.hello.name, offset, input, length, BEP_DEVICE_NAME_MAX);
        break;
    case FOLDER_ID:
        copy_string(p->message.cluster.shared.id, &p->message.cluster.folder_valid,
                    offset, input, length);
        break;
    case FOLDER_LABEL:
        copy_display_text(p->message.cluster.shared.folder.label, offset, input, length,
                          BEP_FOLDER_LABEL_MAX);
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
    case FILE_VERSION:
        memcpy(p->message.index.file.version + offset, input, length);
        break;
    case BLOCK_HASH:
        memcpy(p->message.index.block.hash + offset, input, length);
        break;
    case RESPONSE_DATA:
        return emit(p, BEP_RESPONSE_DATA, input, length);
    case CLOSE_REASON:
        copy_string(p->message.close.reason, 0, offset, input, length);
        break;
    case REQUEST_FOLDER:
        copy_string(p->message.request.folder, &p->message.request.folder_valid,
                    offset, input, length);
        break;
    case REQUEST_NAME:
        copy_string(p->message.request.name, &p->message.request.name_valid,
                    offset, input, length);
        break;
    case REQUEST_HASH:
        memcpy(p->message.request.hash + offset, input, length);
        break;
    }
    return BEP_OK;
}

void bep_parser_init(BepParser *p,
                     const uint8_t local_id[BEP_ID_SIZE],
                     const uint8_t peer_id[BEP_ID_SIZE], BepSink sink,
                     void *context, BepAllocHistory alloc_history)
{
    memset(p, 0, sizeof(*p));
    p->sink = sink;
    p->context = context;
    p->alloc_history = alloc_history;
    if (!local_id || !peer_id || memcmp(local_id, peer_id, BEP_ID_SIZE) == 0) {
        fail(p, BEP_BAD_MESSAGE);
        return;
    }
    memcpy(p->local_id, local_id, BEP_ID_SIZE);
    memcpy(p->peer_id, peer_id, BEP_ID_SIZE);
    prefix(p, HELLO_MAGIC_PREFIX);
}

/* Only consume protobuf input here. The caller handles frame prefixes. */
static uint16_t read_protobuf(BepParser *p, const uint8_t *input, uint16_t length)
{
    uint16_t consumed = 1;
    if (p->step == BYTES) {
        consumed = length;
        if (p->bytes_left < consumed)
            consumed = (uint16_t)p->bytes_left;
        consume(p, consumed);
        read_bytes(p, input, consumed);
    } else {
        consumed = read_varint(p, input, length);
    }
    if (p->status == BEP_OK)
        drain_scopes(p);
    return consumed;
}

static uint8_t *history_byte(const BepParser *p, uint16_t at)
{
    return p->history[at / BEP_LZ4_CHUNK] + (at % BEP_LZ4_CHUNK);
}

static uint16_t history_contiguous(uint16_t at)
{
    return (uint16_t)(BEP_LZ4_CHUNK - (at % BEP_LZ4_CHUNK));
}

static void read_decoded(BepParser *p, uint16_t at, uint16_t length)
{
    while (length && p->status == BEP_OK) {
        uint16_t chunk = history_contiguous(at);
        if (chunk > length)
            chunk = length;
        uint16_t consumed = read_protobuf(p, history_byte(p, at), chunk);
        at += consumed;
        length -= consumed;
    }
}

static void lz4_match(BepParser *p, uint16_t length)
{
    /* Leave room for the final literal run. Copy forward for overlapping matches. */
    uint32_t remaining = p->lz4_size - p->lz4_written;
    if (remaining < 5 || length > remaining - 5) {
        fail(p, BEP_BAD_MESSAGE);
        return;
    }
    uint16_t at = (uint16_t)p->lz4_written;
    uint16_t from = (uint16_t)(p->lz4_written - p->lz4_offset);
    uint16_t dest = at;
    uint16_t left = length;
    while (left) {
        uint16_t span = history_contiguous(dest);
        uint16_t source_span = history_contiguous(from);
        if (span > source_span) span = source_span;
        if (span > left) span = left;
        uint8_t *out = history_byte(p, dest);
        const uint8_t *in = history_byte(p, from);
        for (uint16_t i = 0; i < span; ++i)
            out[i] = in[i];
        dest += span;
        from += span;
        left -= span;
    }
    p->lz4_written += length;
    read_decoded(p, at, length);
}

static uint16_t lz4_read(BepParser *p, const uint8_t *input, uint16_t length)
{
    uint8_t byte = *input;
    uint16_t consumed = 1;
    switch (p->lz4_step) {
    case LZ4_TOKEN:
        p->lz4_token = byte;
        p->lz4_length = byte >> 4;
        p->lz4_step = p->lz4_length == 15 ? LZ4_LITERAL_EXT :
                      p->lz4_length ? LZ4_LITERALS : LZ4_OFFSET_LOW;
        break;
    case LZ4_LITERAL_EXT:
        if (p->lz4_length + byte > p->lz4_size - p->lz4_written)
            goto malformed;
        p->lz4_length += byte;
        if (byte != 255)
            p->lz4_step = LZ4_LITERALS;
        break;
    case LZ4_MATCH_EXT:
        /* Expand as each extension byte arrives to bound the work per feed. */
        lz4_match(p, byte);
        if (byte != 255)
            p->lz4_step = LZ4_TOKEN;
        break;
    case LZ4_LITERALS: {
        consumed = length;
        uint16_t at = (uint16_t)p->lz4_written;
        uint16_t space = history_contiguous(at);
        if (p->lz4_length > p->lz4_size - p->lz4_written)
            goto malformed;
        if (consumed > p->lz4_length)
            consumed = (uint16_t)p->lz4_length;
        if (consumed > p->lz4_input)
            consumed = (uint16_t)p->lz4_input;
        if (consumed > space)
            consumed = space;
        memcpy(history_byte(p, at), input, consumed);
        p->lz4_written += consumed;
        p->lz4_length -= consumed;
        if (!p->lz4_length)
            p->lz4_step = LZ4_OFFSET_LOW;
        read_decoded(p, at, consumed);
        break;
    }
    case LZ4_OFFSET_LOW:
        p->lz4_offset = byte;
        p->lz4_step = LZ4_OFFSET_HIGH;
        break;
    case LZ4_OFFSET_HIGH: {
        p->lz4_offset |= (uint16_t)byte << 8;
        if (!p->lz4_offset || p->lz4_offset > p->lz4_written ||
            p->lz4_size - p->lz4_written < 12)
            goto malformed;
        uint16_t match = (p->lz4_token & 15) + 4;
        lz4_match(p, match);
        p->lz4_step = match == 19 ? LZ4_MATCH_EXT : LZ4_TOKEN;
        break;
    }
    }
    p->lz4_input -= consumed;
    if (!p->lz4_input && p->status == BEP_OK) {
        if (p->lz4_step != LZ4_OFFSET_LOW || p->lz4_written != p->lz4_size)
            goto malformed;
        p->lz4_step = LZ4_NONE;
        drain_scopes(p);
    }
    return consumed;

malformed:
    fail(p, BEP_BAD_MESSAGE);
    return consumed ? consumed : 1;
}

BepStatus bep_parser_feed(BepParser *p, const void *bytes, uint16_t length)
{
    const uint8_t *input = bytes;
    if (!input && length)
        return fail(p, BEP_BAD_MESSAGE);
    p->pause = 0;
    while (length && p->status == BEP_OK && !p->pause) {
        uint16_t consumed = 1;
        if (p->lz4_step != LZ4_NONE) {
            consumed = lz4_read(p, input, length);
        } else if (p->state == PROTOBUF) {
            consumed = read_protobuf(p, input, length);
        } else {
            read_prefix(p, *input);
            if (p->status == BEP_OK)
                drain_scopes(p);
        }
        input += consumed;
        length -= consumed;
    }
    p->pending_length = p->pause ? length : 0;
    p->pending = p->pending_length ? input : NULL;
    return p->status;
}

BepStatus bep_parser_finish(const BepParser *p)
{
    if (p->status != BEP_OK)
        return p->status;
    if (p->pending_length) return BEP_TRUNCATED;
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

static void put_length(Writer *w, uint16_t field, uint32_t length)
{
    put_varint(w, ((uint64_t)field << 3) | 2);
    put_varint(w, length);
}

static void put_data(Writer *w, uint16_t field, const void *data, uint16_t length)
{
    put_length(w, field, length);
    put(w, data, length);
}

typedef struct {
    const uint8_t *next, *end;
    uint64_t id, value;
    uint8_t seen;
} VersionReader;

static int vector_number(const uint8_t **next, const uint8_t *end, uint64_t *value)
{
    *value = 0;
    for (uint8_t shift = 0; shift < 64 && *next < end; shift += 7) {
        uint8_t byte = *(*next)++;
        if (shift == 63 && byte > 1) return 0;
        *value |= (uint64_t)(byte & 127) << shift;
        if (!(byte & 128)) return 1;
    }
    return 0;
}

/* The wire vector contains a repeated list of Counter messages sorted by ID. */
static int next_counter(VersionReader *reader)
{
    uint64_t length, id = 0, value = 0;
    uint8_t fields = 0;
    if (reader->next == reader->end) return 0;
    if (*reader->next++ != 10 ||
        !vector_number(&reader->next, reader->end, &length) ||
        length > (uint64_t)(reader->end - reader->next))
        return -1;
    const uint8_t *end = reader->next + (size_t)length;
    while (reader->next < end) {
        uint8_t key = *reader->next++;
        if (key == 8 && !(fields & 1)) {
            if (!vector_number(&reader->next, end, &id)) return -1;
            fields |= 1;
        } else if (key == 16 && !(fields & 2)) {
            if (!vector_number(&reader->next, end, &value)) return -1;
            fields |= 2;
        } else {
            return -1;
        }
    }
    if (!value || (reader->seen && id <= reader->id)) return -1;
    reader->seen = 1;
    reader->id = id;
    reader->value = value;
    return 1;
}

BepVersionOrder bep_version_compare(const BepFile *left, const BepFile *right)
{
    if (left->version_len > BEP_VERSION_MAX || right->version_len > BEP_VERSION_MAX)
        return BEP_VERSION_INVALID;
    VersionReader a = {left->version, left->version + left->version_len, 0, 0, 0};
    VersionReader b = {right->version, right->version + right->version_len, 0, 0, 0};
    int has_a = next_counter(&a), has_b = next_counter(&b);
    int older = 0, newer = 0;
    while (has_a > 0 || has_b > 0) {
        if (has_a < 0 || has_b < 0) return BEP_VERSION_INVALID;
        if (!has_b || (has_a && a.id < b.id)) {
            newer = 1;
            has_a = next_counter(&a);
        } else if (!has_a || b.id < a.id) {
            older = 1;
            has_b = next_counter(&b);
        } else {
            older |= a.value < b.value;
            newer |= a.value > b.value;
            has_a = next_counter(&a);
            has_b = next_counter(&b);
        }
    }
    if (has_a < 0 || has_b < 0) return BEP_VERSION_INVALID;
    if (older && newer) return BEP_VERSION_CONCURRENT;
    if (older) return BEP_VERSION_OLDER;
    return newer ? BEP_VERSION_NEWER : BEP_VERSION_EQUAL;
}

static void put_counter(Writer *vector, uint64_t id, uint64_t value)
{
    uint8_t bytes[22];
    Writer counter = {bytes, sizeof(bytes), 0, 0};
    put_number(&counter, 1, id);
    put_number(&counter, 2, value);
    put_data(vector, 1, bytes, counter.used);
}

int bep_version_advance(BepFile *file, const uint8_t device[BEP_ID_SIZE], uint64_t unix_time)
{
    if (file->version_len > BEP_VERSION_MAX) return 0;
    uint64_t id = 0;
    for (uint8_t i = 0; i < 8; ++i) id = (id << 8) | device[i];
    uint8_t bytes[BEP_VERSION_MAX];
    Writer vector = {bytes, sizeof(bytes), 0, 0};
    VersionReader old = {file->version, file->version + file->version_len, 0, 0, 0};
    int added = 0, result;
    while ((result = next_counter(&old)) > 0) {
        if (!added && id <= old.id) {
            uint64_t previous = id == old.id ? old.value : 0;
            if (previous == UINT64_MAX) return 0;
            uint64_t counter = previous + 1;
            put_counter(&vector, id, unix_time > counter ? unix_time : counter);
            added = 1;
            if (id == old.id) continue;
        }
        put_counter(&vector, old.id, old.value);
    }
    if (result < 0) return 0;
    if (!added) put_counter(&vector, id, unix_time ? unix_time : 1);
    if (vector.failed) return 0;
    memcpy(file->version, bytes, vector.used);
    file->version_len = (uint8_t)vector.used;
    file->modified_by = id;
    return 1;
}

int bep_version_edit_conflicts(const BepFile *installed, const BepFile *peer,
                               const uint8_t device[BEP_ID_SIZE])
{
    if (bep_version_compare(installed, peer) != BEP_VERSION_OLDER) return 0;
    /* Try the smallest possible increment. If that leaves both devices
     * ahead on different counters, a later clock cannot change the result. */
    BepFile edit = *installed;
    return bep_version_advance(&edit, device, 1) &&
           bep_version_compare(&edit, peer) == BEP_VERSION_CONCURRENT;
}

static uint16_t checked_length(const char *value, uint16_t maximum)
{
    if (!value) return 0;
    uint16_t length = 0;
    while (value[length]) {
        if (length == maximum) return 0;
        ++length;
    }
    return length;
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

static uint16_t end_frame_with_tail(Writer *w, uint32_t tail)
{
    if (w->failed) return 0;
    uint8_t *length = w->output + 2 + w->output[1];
    uint32_t body = w->used - (length - w->output) - 4 + tail;
    if (body > BEP_FRAME_MAX) return 0;
    length[0] = (uint8_t)(body >> 24);
    length[1] = (uint8_t)(body >> 16);
    length[2] = (uint8_t)(body >> 8);
    length[3] = (uint8_t)body;
    return w->used;
}

static uint16_t end_frame(Writer *w)
{
    return end_frame_with_tail(w, 0);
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

uint16_t bep_encode_cluster_folders(void *output, uint16_t capacity, const BepClusterEntry *folders,
                            uint16_t count, const uint8_t *local_id, const uint8_t *peer_id)
{
    Writer w = begin_frame(output, capacity, MSG_CLUSTER);
    if (count && (!folders || !local_id || !peer_id)) return 0;
    for (uint16_t i = 0; i < count; ++i) {
        const BepClusterEntry *folder = &folders[i];
        uint16_t length = checked_length(folder->id, BEP_FOLDER_MAX);
        if (!length || folder->local_sequence > INT64_MAX || folder->peer_sequence > INT64_MAX)
            return 0;
        enum { DEVICE_LENGTH = 2 + BEP_ID_SIZE + 2 };
        uint8_t local[22], peer[22];
        Writer l = {local, sizeof(local), 0, 0}, r = {peer, sizeof(peer), 0, 0};
        if (folder->local_id) {
            put_number(&l, 6, folder->local_sequence);
            put_number(&l, 8, folder->local_id);
        }
        if (folder->peer_id && folder->peer_sequence) {
            put_number(&r, 6, folder->peer_sequence);
            put_number(&r, 8, folder->peer_id);
        }
        put_length(&w, 1, 2 + length + 2 + 2 * (3 + DEVICE_LENGTH) + l.used + r.used);
        put_data(&w, 1, folder->id, length);
        put_number(&w, 3, 2); /* FOLDER_TYPE_RECEIVE_ONLY */
        put_length(&w, 16, DEVICE_LENGTH + l.used);
        put_data(&w, 1, local_id, BEP_ID_SIZE);
        put_number(&w, 4, 1);
        put(&w, local, l.used);
        put_length(&w, 16, DEVICE_LENGTH + r.used);
        put_data(&w, 1, peer_id, BEP_ID_SIZE);
        put_number(&w, 4, 1);
        put(&w, peer, r.used);
    }
    return end_frame(&w);
}

uint16_t bep_encode_cluster_delta(void *output, uint16_t capacity, const char *folder,
                            const uint8_t local_id[BEP_ID_SIZE], const uint8_t peer_id[BEP_ID_SIZE],
                            uint64_t index_id, uint64_t sequence)
{
    BepClusterEntry entry = {folder, 0, 0, index_id, sequence};
    return bep_encode_cluster_folders(output, capacity, &entry, folder != 0, local_id, peer_id);
}

uint16_t bep_encode_cluster(void *output, uint16_t capacity, const char *folder,
                           const uint8_t local_id[BEP_ID_SIZE], const uint8_t peer_id[BEP_ID_SIZE])
{
    return bep_encode_cluster_delta(output, capacity, folder, local_id, peer_id, 0, 0);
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

uint16_t bep_encode_index_block(void *output, uint16_t capacity, const BepBlock *block)
{
    /* Field 16 has a two-byte key and the block length always fits one byte.
     * Reserve the prefix so the hash can be written directly to the wire. */
    if (!output || capacity < 3 || !block || !block->hash_valid ||
        block->offset > INT64_MAX || block->size > BEP_BLOCK_MAX) return 0;
    Writer encoded = {output, capacity, 3, 0};
    put_number(&encoded, 1, block->offset);
    put_number(&encoded, 2, block->size);
    put_data(&encoded, 3, block->hash, BEP_HASH_SIZE);
    if (encoded.failed) return 0;
    encoded.output[0] = 0x82;
    encoded.output[1] = 0x01;
    encoded.output[2] = (uint8_t)(encoded.used - 3);
    return encoded.used;
}

uint16_t bep_encode_installed(void *output, uint16_t capacity, const char *folder,
                              const BepFile *file, uint32_t block_bytes, uint32_t sequence)
{
    if (!file || !file->version_len || file->version_len > BEP_VERSION_MAX ||
        file->type > INT32_MAX || file->size > INT64_MAX || file->block_size > INT32_MAX)
        return 0;
    uint8_t metadata[384];
    Writer meta = {metadata, sizeof(metadata), 0, 0};
    uint16_t nameLen = checked_length(file->name, BEP_PATH_MAX);
    uint16_t folderLen = checked_length(folder, BEP_FOLDER_MAX);
    if (!folderLen || !nameLen || !sequence || block_bytes > BEP_FRAME_MAX) return 0;
    put_data(&meta, 1, file->name, nameLen);
    put_number(&meta, 2, file->type);
    put_number(&meta, 3, file->size);
    put_number(&meta, 4, 0666);
    put_number(&meta, 5, file->modified_s);
    put_number(&meta, 6, file->deleted != 0);
    put_number(&meta, 8, 1);
    put_data(&meta, 9, file->version, file->version_len);
    put_number(&meta, 10, sequence);
    put_number(&meta, 11, file->modified_ns);
    put_number(&meta, 12, file->modified_by);
    put_number(&meta, 13, file->block_size);
    if (meta.failed) return 0;
    Writer w = begin_frame(output, capacity, MSG_INDEX_UPDATE);
    put_data(&w, 1, folder, folderLen);
    put_number(&w, 3, sequence);
    put_number(&w, 4, sequence - 1);
    put_length(&w, 2, (uint32_t)meta.used + block_bytes);
    put(&w, metadata, meta.used);
    return end_frame_with_tail(&w, block_bytes);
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

uint16_t bep_encode_response_header(void *output, uint16_t capacity, uint32_t id, uint32_t size)
{
    if (id > INT32_MAX || !size || size > BEP_BLOCK_MAX) return 0;
    Writer w = begin_frame(output, capacity, MSG_RESPONSE);
    put_number(&w, 1, id);
    put_varint(&w, 18);
    put_varint(&w, size);
    return end_frame_with_tail(&w, size);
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
