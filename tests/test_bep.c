#include "bep.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    unsigned hello, clusters, index_begin, index_end;
    unsigned file_begin, file_end, blocks, response_begin, response_end;
    unsigned requests, pings, closes, data_length;
    uint8_t stop_on_ping;
    BepParser *pause_requests;
    char data[16];
    BepHello greeting;
    BepSharedFolder shared[4];
    unsigned shared_count;
    BepIndex index, file_begin_index;
    BepFile file;
    BepBlock block;
    BepResponse response;
    BepIncomingRequest request;
    BepClose close;
} Events;

static const uint8_t local[BEP_ID_SIZE] = {1};
static const uint8_t peer[BEP_ID_SIZE] = {2};

static int collect(void *context, BepEvent event, const void *data, uint16_t len)
{
    Events *e = context;
    switch (event) {
    case BEP_HELLO: ++e->hello; e->greeting = *(const BepHello *)data; break;
    case BEP_CLUSTER_FOLDER:
        assert(e->shared_count < sizeof(e->shared) / sizeof(e->shared[0]));
        e->shared[e->shared_count++] = *(const BepSharedFolder *)data;
        break;
    case BEP_CLUSTER: ++e->clusters; break;
    case BEP_INDEX_BEGIN: ++e->index_begin; break;
    case BEP_FILE_BEGIN: ++e->file_begin; e->file_begin_index = *(const BepIndex *)data; break;
    case BEP_BLOCK: ++e->blocks; e->block = *(const BepBlock *)data; break;
    case BEP_FILE_END: ++e->file_end; e->file = *(const BepFile *)data; break;
    case BEP_INDEX_END: ++e->index_end; e->index = *(const BepIndex *)data; break;
    case BEP_RESPONSE_BEGIN: ++e->response_begin; break;
    case BEP_RESPONSE_DATA:
        assert(e->data_length + len <= sizeof(e->data));
        memcpy(e->data + e->data_length, data, len);
        e->data_length += len;
        break;
    case BEP_RESPONSE_END:
        ++e->response_end;
        e->response = *(const BepResponse *)data;
        break;
    case BEP_REQUEST:
        ++e->requests;
        e->request = *(const BepIncomingRequest *)data;
        if (e->pause_requests) e->pause_requests->pause = 1;
        break;
    case BEP_PING:
        ++e->pings;
        return e->stop_on_ping;
    case BEP_CLOSE: ++e->closes; e->close = *(const BepClose *)data; break;
    }
    return 0;
}

static uint8_t history[BEP_LZ4_CHUNKS][BEP_LZ4_CHUNK];
static uint8_t *allocate_history(void *context, uint16_t slot)
{
    (void)context;
    return history[slot];
}

static void hello(BepParser *p, Events *e, uint16_t chunk)
{
    uint8_t wire[BEP_TX_CAPACITY];
    uint16_t n = bep_encode_hello(wire, sizeof(wire), "Palm", "0.1", 123);
    uint16_t offset = 0;
    assert(n == 36);
    assert(memcmp(wire, "\x2e\xa7\xd9\x0b\x00\x1e", 6) == 0);
    assert(memcmp(wire + n - 4, "\x20\x01\x28\x7b", 4) == 0);
    memset(e, 0, sizeof(*e));
    bep_parser_init(p, local, peer, collect, e, allocate_history);
    while (offset < n) {
        uint16_t piece = (uint16_t)(n - offset);
        if (piece > chunk)
            piece = chunk;
        assert(bep_parser_feed(p, wire + offset, piece) == BEP_OK);
        offset += piece;
    }
    assert(e->hello == 1);
    assert(strcmp(e->greeting.name, "Palm") == 0);
    assert(bep_parser_finish(p) == BEP_OK);
}

static void one_byte_at_a_time(BepParser *p, const uint8_t *wire, uint16_t len)
{
    uint16_t i;
    for (i = 0; i < len; ++i)
        assert(bep_parser_feed(p, wire + i, 1) == BEP_OK);
}

static void test_cluster(void)
{
    BepParser p;
    Events e;
    uint8_t wire[BEP_TX_CAPACITY];
    const uint8_t extras[] = {0x30, 0xac, 0x02, 0x40, 0x7b, 0x52, 0x01, 0xff};
    uint16_t n;

    hello(&p, &e, 2);
    n = bep_encode_cluster(wire, sizeof(wire), "share", local, peer);
    assert(n == 95);
    assert(wire[0] == 0 && wire[1] == 0);
    /* Add sequence, IndexID, and encryption token after the desktop ID. */
    wire[n - 37] += sizeof(extras);
    wire[7] += sizeof(extras);
    wire[5] += sizeof(extras);
    memcpy(wire + n, extras, sizeof(extras));
    one_byte_at_a_time(&p, wire, n + sizeof(extras));
    assert(e.clusters == 1 && e.shared_count == 1);
    const BepClusterFolder *share = &e.shared[0].folder;
    assert(strcmp(e.shared[0].id, "share") == 0);
    assert(share->has_local && share->has_peer);
    assert(share->max_sequence == 300 && share->index_id == 123);
    assert(share->encrypted && !share->paused);

    hello(&p, &e, 2);
    n = bep_encode_cluster_delta(wire, sizeof(wire), "share", local, peer,
                                 UINT64_MAX, INT64_MAX);
    assert(n);
    one_byte_at_a_time(&p, wire, n);
    assert(e.clusters == 1 && e.shared_count == 1);
    assert(e.shared[0].folder.max_sequence == INT64_MAX);
    assert(e.shared[0].folder.index_id == UINT64_MAX);
    /* Exercise continuations both within and between input buffers. */
    for (uint16_t split = 0; split <= n; ++split) {
        hello(&p, &e, 32);
        assert(bep_parser_feed(&p, wire, split) == BEP_OK);
        assert(bep_parser_feed(&p, wire + split, n - split) == BEP_OK);
        assert(bep_parser_finish(&p) == BEP_OK);
        assert(e.clusters == 1 && e.shared_count == 1);
        assert(e.shared[0].folder.max_sequence == INT64_MAX);
        assert(e.shared[0].folder.index_id == UINT64_MAX);
    }
    assert(!bep_encode_cluster_delta(wire, sizeof(wire), "share", local, peer,
                                     1, (uint64_t)INT64_MAX + 1));
    assert(!bep_encode_cluster(wire, sizeof(wire), "share", NULL, peer));
    assert(!bep_encode_cluster(wire, sizeof(wire), "share", local, NULL));

    n = bep_encode_cluster(wire, sizeof(wire), NULL, local, peer);
    assert(n == 6 && bep_parser_feed(&p, wire, n) == BEP_OK);
    assert(e.clusters == 2 && e.shared_count == 1);
    n = bep_encode_cluster(wire, sizeof(wire), "share", local, peer);
    uint8_t second[BEP_TX_CAPACITY];
    uint16_t other = bep_encode_cluster(second, sizeof(second), "other", local, peer);
    assert(n == 95 && other == 95);
    memcpy(wire + n, second + 6, other - 6);
    wire[5] += other - 6;
    one_byte_at_a_time(&p, wire, n + other - 6);
    assert(e.clusters == 3 && e.shared_count == 3);
    assert(strcmp(e.shared[1].id, "share") == 0);
    assert(strcmp(e.shared[2].id, "other") == 0);

    /* A label longer than the display buffer must not change the folder ID. */
    hello(&p, &e, 2);
    const uint8_t label_length = BEP_FOLDER_LABEL_MAX + 1;
    const uint8_t labeled[] = {0, 0, 0, 0, 0, 7 + label_length,
                              0x0a, 5 + label_length, 0x12, label_length};
    memcpy(wire, labeled, sizeof(labeled));
    memset(wire + sizeof(labeled), 'X', label_length);
    memcpy(wire + sizeof(labeled), "Books", 5);
    wire[sizeof(labeled) + 5] = '\n';
    memcpy(wire + sizeof(labeled) + label_length, "\x0a\x01" "a", 3);
    one_byte_at_a_time(&p, wire, sizeof(labeled) + label_length + 3);
    assert(e.clusters == 1 && e.shared_count == 1);
    assert(strcmp(e.shared[0].id, "a") == 0);
    assert(strncmp(e.shared[0].folder.label, "Books?", 6) == 0);
    assert(strlen(e.shared[0].folder.label) == BEP_FOLDER_LABEL_MAX);
}

static void test_frames(void)
{
    BepParser p;
    Events e;
    uint8_t wire[BEP_TX_CAPACITY];
    uint16_t n;
    /* A top-level update with a block before its name and the file before
     * its folder. Fixed wire types and unknown fields must be skippable. */
    const uint8_t index[] = {
        0, 2, 8, 2, 0, 0, 0, 72,
        0x12, 54, 0x82, 1, 38,
        0x1a, 32, 0xa0, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
        0xa8, 0xa9, 0xaa, 0xab, 0xac, 0xad, 0xae, 0xaf,
        0xb0, 0xb1, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7,
        0xb8, 0xb9, 0xba, 0xbb, 0xbc, 0xbd, 0xbe, 0xbf,
        0x10, 3, 0x08, 2,
        0x0a, 7, 'd', 'i', 'r', '/', 'a', '.', 'c',
        0x18, 5, 0x50, 12,
        0x0a, 5, 's', 'h', 'a', 'r', 'e', 0x18, 12, 0x20, 9,
        0x7d, 0, 1, 2, 3
    };
    const uint8_t response[] = {0, 2, 8, 4, 0, 0, 0, 7,
                                0x12, 3, 'a', 'b', 'c', 0x08, 9};
    hello(&p, &e, 1);
    one_byte_at_a_time(&p, index, sizeof(index));
    assert(e.index_begin == 1 && e.index_end == 1 && e.file_begin == 1 &&
           e.file_end == 1 && e.blocks == 1);
    assert(e.index.update && e.index.folder_valid && e.index.folder_seen);
    assert(!e.file_begin_index.folder_seen);
    assert(e.index.last_sequence == 12 && e.index.prev_sequence == 9);
    assert(strcmp(e.index.folder, "share") == 0 && e.file.name_valid);
    assert(strcmp(e.file.name, "dir/a.c") == 0 && e.file.size == 5);
    assert(e.file.sequence == 12 && e.block.offset == 2 && e.block.size == 3);
    assert(e.block.hash_valid && e.block.hash[0] == 0xa0 && e.block.hash[31] == 0xbf);

    /* Stock Syncthing puts the folder first. Expose it before streaming entries. */
    memcpy(wire, index, 8);
    memcpy(wire + 8, index + 64, 7);
    memcpy(wire + 15, index + 8, 56);
    memcpy(wire + 71, index + 71, sizeof(index) - 71);
    one_byte_at_a_time(&p, wire, sizeof(index));
    assert(e.file_begin == 2 && e.index_end == 2);
    assert(e.file_begin_index.folder_valid && strcmp(e.file_begin_index.folder, "share") == 0);

    n = bep_encode_response_header(wire, sizeof(wire), 9, 3);
    assert(n + 3 == sizeof(response));
    memcpy(wire + n, "abc", 3);
    n += 3;
    n += bep_encode_ping(wire + n, (uint16_t)(sizeof(wire) - n));
    assert(n == sizeof(response) + 8);
    assert(bep_parser_feed(&p, wire, n) == BEP_OK);
    assert(e.response_begin == 1 && e.response_end == 1 && e.pings == 1);
    assert(e.response.id == 9 && e.response.code == BEP_RESPONSE_OK);
    assert(e.response.data_size == 3 && e.data_length == 3 &&
           memcmp(e.data, "abc", 3) == 0);

    n = bep_encode_request(wire, sizeof(wire), 77, "share", "dir/a.c", 8, &e.block);
    assert(n != 0 && wire[3] == 3);
    assert(memcmp(wire + n - 2, "\x48\x08", 2) == 0);
    assert(bep_parser_feed(&p, wire, n) == BEP_OK);
    assert(e.requests == 1 && e.request.id == 77);
    assert(e.request.folder_valid && strcmp(e.request.folder, "share") == 0);
    assert(e.request.name_valid && strcmp(e.request.name, "dir/a.c") == 0);
    assert(e.request.offset == e.block.offset && e.request.size == e.block.size);
    assert(e.request.block_no == 8 && e.request.hash_valid &&
           memcmp(e.request.hash, e.block.hash, BEP_HASH_SIZE) == 0);
    n = bep_encode_error(wire, sizeof(wire), 77, BEP_RESPONSE_NO_FILE);
    assert(n != 0 && bep_parser_feed(&p, wire, n) == BEP_OK);
    assert(e.response_end == 2 && e.response.code == BEP_RESPONSE_NO_FILE);
    assert(e.response.id == 77 && e.response.data_size == 0);
    n = bep_encode_empty_index(wire, sizeof(wire), "share");
    assert(n != 0 && bep_parser_feed(&p, wire, n) == BEP_OK);
    assert(e.index_end == 3 && !e.index.update && e.index.folder_valid);
    n = bep_encode_close(wire, sizeof(wire), "done");
    assert(n != 0 && bep_parser_feed(&p, wire, n) == BEP_OK);
    assert(e.closes == 1 && strcmp(e.close.reason, "done") == 0);
    assert(bep_parser_finish(&p) == BEP_OK);
    assert(bep_parser_feed(&p, wire, 1) == BEP_BAD_MESSAGE);
}

static void test_pipelined_requests(void)
{
    BepParser p;
    Events e;
    uint8_t wire[BEP_TX_CAPACITY];
    BepBlock block = {.size = BEP_BLOCK_MIN, .hash = {23}, .hash_valid = 1};
    uint16_t first = bep_encode_request(wire, sizeof(wire), 1, "share", "a", 0, &block);
    uint16_t second = bep_encode_request(wire + first, sizeof(wire) - first,
                                         2, "share", "b", 0, &block);
    uint16_t end = first + second;
    uint16_t ping = bep_encode_ping(wire + end, sizeof(wire) - end);
    assert(first && second && ping);
    hello(&p, &e, 32);
    e.pause_requests = &p;
    assert(bep_parser_feed(&p, wire, end + ping) == BEP_OK);
    assert(e.requests == 1 && e.request.id == 1 && !e.pings);
    assert(p.pending == wire + first && p.pending_length == second + ping);
    assert(bep_parser_finish(&p) == BEP_TRUNCATED);
    assert(bep_parser_feed(&p, p.pending, p.pending_length) == BEP_OK);
    assert(e.requests == 2 && e.request.id == 2 && !e.pings);
    assert(p.pending == wire + end && p.pending_length == ping);
    assert(bep_parser_feed(&p, p.pending, p.pending_length) == BEP_OK);
    assert(e.pings == 1 && !p.pending && !p.pending_length);
    assert(bep_parser_finish(&p) == BEP_OK);
    assert(bep_parser_feed(&p, wire, first) == BEP_OK);
    assert(e.requests == 3 && !p.pending && !p.pending_length);
    assert(bep_parser_finish(&p) == BEP_OK);
}

static void put_be32(uint8_t *out, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i)
        out[i] = (uint8_t)(value >> (24 - 8 * i));
}

static void test_lz4(void)
{
    BepParser p;
    Events e;
    /* Compressed Response: id=7, data="abcabcabcab". The final token's
     * low nibble is deliberately nonzero and must be ignored. */
    uint8_t response[] = {
        0, 4, 8, 4, 16, 1, 0, 0, 0, 21, 0, 0, 0, 15,
        0xff, 0, 8, 7, 18, 11, 'a', 'b', 'c', 'a', 'b', 'c', 'a', 'b', 'c', 'a', 'b'
    };
    uint8_t index[] = {
        0, 4, 8, 1, 16, 1, 0, 0, 0, 0, 0, 0, 0, 0,
        0x5f, 0x7a, 0xf0, 0xa2, 0x04, 'x', 1, 0
    };
    uint8_t wire[512];
    memcpy(wire, index, sizeof(index));
    unsigned used = sizeof(index);
    /* Unknown length-delimited field of 70,000 bytes, mostly an overlapping
     * match with offset 1. The decoded stream wraps the 64 KiB history. */
    unsigned extra = 69999 - 19;
    while (extra >= 255) {
        wire[used++] = 255;
        extra -= 255;
    }
    wire[used++] = (uint8_t)extra;
    const uint8_t tail[] = {0x50, 10, 3, 'a', 'b', 'c'};
    memcpy(wire + used, tail, sizeof(tail));
    used += sizeof(tail);
    put_be32(wire + 6, used - 10);
    put_be32(wire + 10, 70009);
    hello(&p, &e, 32);
    one_byte_at_a_time(&p, wire, (uint16_t)(used - 1));
    assert(bep_parser_finish(&p) == BEP_TRUNCATED && !e.index_end);
    assert(bep_encode_ping(wire + used, (uint16_t)(sizeof(wire) - used)) == 8);
    assert(bep_parser_feed(&p, wire + used - 1, 9) == BEP_OK);
    assert(e.index_end == 1 && strcmp(e.index.folder, "abc") == 0 && e.pings == 1);

    /* Refuse invalid offsets and output lengths without completing the frame. */
    for (unsigned i = 0; i < 3; ++i) {
        hello(&p, &e, 32);
        wire[20] = i == 0 ? 0 : (i == 1 ? 6 : 1);
        put_be32(wire + 10, i == 2 ? 70010 : 70009);
        assert(bep_parser_feed(&p, wire, (uint16_t)used) == BEP_BAD_MESSAGE);
        assert(!e.index_end);
    }

    hello(&p, &e, 32);
    one_byte_at_a_time(&p, response, sizeof(response));
    assert(e.response_end == 1 && e.response.id == 7 && e.data_length == 11);
    assert(memcmp(e.data, "abcabcabcab", 11) == 0);

    hello(&p, &e, 32);
    p.alloc_history = NULL;
    assert(bep_parser_feed(&p, response, sizeof(response)) == BEP_NO_MEMORY);
    assert(!e.response_begin);
}

static void test_malformed(void)
{
    BepParser p;
    Events e;
    uint8_t wire[BEP_TX_CAPACITY];
    uint16_t n;
    const uint8_t compressed[] = {0, 2, 0x10, 2};
    const uint8_t bad_length[] = {0, 2, 8, 1, 0, 0, 0, 2, 0x12, 0x01};
    const uint8_t split_key[] = {0, 2, 8, 1, 0, 0, 0, 5, 0x12, 1, 0x80, 0x08, 0};
    const uint8_t repeated_data[] = {0, 2, 8, 4, 0, 0, 0, 4, 0x12, 0, 0x12, 0};
    const uint8_t wrong_wire[] = {0, 2, 8, 4, 0, 0, 0, 2, 0x1a, 0};
    const uint8_t bad_label[] = {0, 0, 0, 0, 0, 4, 0x0a, 2, 0x10, 1};
    const uint8_t overflowing_ns[] = {
        0, 2, 8, 1, 0, 0, 0, 8, 0x12, 6, 0x58, 0x80, 0x80, 0x80, 0x80, 0x10
    };
    const uint8_t unsigned_overflow[] = {
        0, 2, 8, 1, 0, 0, 0, 11,
        0x18, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x02
    };
    hello(&p, &e, 32);
    assert(bep_parser_feed(&p, compressed, sizeof(compressed)) == BEP_COMPRESSED);
    hello(&p, &e, 32);
    assert(bep_parser_feed(&p, bad_length, sizeof(bad_length)) == BEP_BAD_MESSAGE);
    assert(e.index_end == 0 && e.file_begin == 0);
    hello(&p, &e, 32);
    assert(bep_parser_feed(&p, split_key, sizeof(split_key)) == BEP_BAD_MESSAGE);
    assert(e.file_begin == 1 && e.file_end == 0);
    hello(&p, &e, 32);
    assert(bep_parser_feed(&p, repeated_data, sizeof(repeated_data)) == BEP_BAD_MESSAGE);
    assert(e.response_begin == 1 && e.response_end == 0);
    hello(&p, &e, 32);
    assert(bep_parser_feed(&p, wrong_wire, sizeof(wrong_wire)) == BEP_BAD_MESSAGE);
    assert(e.response_begin == 1 && e.response_end == 0);
    hello(&p, &e, 32);
    assert(bep_parser_feed(&p, bad_label, sizeof(bad_label)) == BEP_BAD_MESSAGE);
    assert(!e.clusters && !e.shared_count);
    hello(&p, &e, 32);
    assert(bep_parser_feed(&p, overflowing_ns, sizeof(overflowing_ns)) == BEP_BAD_MESSAGE);
    assert(!e.file_end && !e.index_end);
    hello(&p, &e, 32);
    assert(bep_parser_feed(&p, unsigned_overflow, sizeof(unsigned_overflow)) == BEP_BAD_MESSAGE);
    assert(e.index_end == 0);

    hello(&p, &e, 32);
    n = bep_encode_ping(wire, sizeof(wire));
    assert(n == 8 && bep_parser_feed(&p, wire, n - 1) == BEP_OK);
    assert(bep_parser_finish(&p) == BEP_TRUNCATED);
    e.stop_on_ping = 1;
    assert(bep_parser_feed(&p, wire + n - 1, 1) == BEP_STOPPED);
    assert(bep_parser_finish(&p) == BEP_STOPPED);
    assert(bep_encode_cluster(wire, 10, "share", local, peer) == 0);
    assert(bep_encode_ping(wire, 7) == 0);
    assert(bep_encode_ping(NULL, 20) == 0);
    assert(!bep_encode_response_header(wire, sizeof(wire), UINT32_MAX, 1));
}

typedef struct { uint32_t bytes; unsigned complete; } LargeResponse;

static int collect_large(void *context, BepEvent event, const void *data, uint16_t length)
{
    LargeResponse *r = context;
    if (event == BEP_RESPONSE_DATA) {
        assert(length > 0 && length <= 4096 && r->complete == 0);
        r->bytes += length;
    } else if (event == BEP_RESPONSE_END) {
        const BepResponse *response = data;
        assert(response->id == 13 && response->code == BEP_RESPONSE_OK);
        assert(r->bytes == BEP_BLOCK_MAX && response->data_size == BEP_BLOCK_MAX);
        ++r->complete;
    }
    return 0;
}

static void test_largest_block(void)
{
    const uint8_t before[] = {0, 2, 8, 4, 1, 0, 0, 7, 0x12, 0x80, 0x80, 0x80, 8};
    const uint8_t after[] = {0x08, 13};
    uint8_t chunk[4096] = {0};
    LargeResponse response = {0, 0};
    uint32_t i;
    BepParser p;
    Events e;
    hello(&p, &e, 7);
    p.sink = collect_large;
    p.context = &response;
    one_byte_at_a_time(&p, before, sizeof(before));
    for (i = 0; i < BEP_BLOCK_MAX; i += sizeof(chunk))
        assert(bep_parser_feed(&p, chunk, sizeof(chunk)) == BEP_OK);
    assert(bep_parser_finish(&p) == BEP_TRUNCATED);
    one_byte_at_a_time(&p, after, sizeof(after));
    assert(response.complete == 1 && bep_parser_finish(&p) == BEP_OK);
}

static void test_installed_index(void)
{
    BepParser parser;
    Events events;
    uint8_t wire[512];
    BepFile file = {
        .name = "folder/file", .size = 15, .block_size = 131072,
        .modified_s = 1700000000, .modified_ns = 421, .modified_by = 42,
        .version = {0x0a, 4, 8, 42, 16, 1}, .version_len = 6
    };
    BepBlock block = {.offset = 0, .size = 15, .hash = {5}, .hash_valid = 1};
    uint8_t blockWire[BEP_INDEX_BLOCK_BYTES];
    unsigned repeats = 2048;
    uint16_t blockLen = bep_encode_index_block(blockWire, sizeof(blockWire), &block);
    assert(blockLen && (uint32_t)blockLen * repeats > UINT16_MAX);
    hello(&parser, &events, 1);
    uint16_t len = bep_encode_installed(wire, sizeof(wire), "share", &file,
                                        (uint32_t)blockLen * repeats, 4);
    assert(len);
    one_byte_at_a_time(&parser, wire, len);
    assert(bep_parser_finish(&parser) == BEP_TRUNCATED);
    for (unsigned i = 0; i < repeats; ++i)
        one_byte_at_a_time(&parser, blockWire, blockLen);
    assert(bep_parser_finish(&parser) == BEP_OK);
    assert(events.index.update && events.index.last_sequence == 4 && events.index.prev_sequence == 3);
    assert(events.file_end == 1 && events.blocks == repeats && events.file.sequence == 4);
    assert(events.file.modified_s == file.modified_s && events.file.modified_ns == file.modified_ns &&
           events.file.modified_by == file.modified_by);
    assert(events.file.version_len == file.version_len &&
           memcmp(events.file.version, file.version, file.version_len) == 0);
    assert(memcmp(events.block.hash, block.hash, sizeof(block.hash)) == 0);
    assert(!bep_encode_installed(wire, sizeof(wire), "share", &file, BEP_FRAME_MAX, 4));
    assert(!bep_encode_installed(wire, 8, "share", &file, blockLen, 4));

    block.offset = INT64_MAX;
    block.size = BEP_BLOCK_MAX;
    blockLen = bep_encode_index_block(blockWire, sizeof(blockWire), &block);
    assert(blockLen > 3 && blockLen <= sizeof(blockWire));
    assert(!bep_encode_index_block(blockWire, blockLen - 1, &block));
    assert(bep_encode_index_block(blockWire, blockLen, &block) == blockLen);
    len = bep_encode_installed(wire, sizeof(wire), "share", &file, blockLen, 5);
    assert(len && len + blockLen <= sizeof(wire));
    memcpy(wire + len, blockWire, blockLen);
    hello(&parser, &events, 32);
    assert(bep_parser_feed(&parser, wire, len + blockLen) == BEP_OK);
    assert(bep_parser_finish(&parser) == BEP_OK);
    assert(events.blocks == 1 && events.file_end == 1 && events.index_end == 1);
    assert(events.block.offset == block.offset && events.block.size == block.size);
    assert(events.block.hash_valid && !memcmp(events.block.hash, block.hash, sizeof(block.hash)));
    assert(!bep_encode_index_block(blockWire, 2, &block));
    assert(!bep_encode_index_block(NULL, sizeof(blockWire), &block));
    ++block.offset;
    assert(!bep_encode_index_block(blockWire, sizeof(blockWire), &block));
    block.offset = 0;
    ++block.size;
    assert(!bep_encode_index_block(blockWire, sizeof(blockWire), &block));
    block.size = 15;
    block.hash_valid = 0;
    assert(!bep_encode_index_block(blockWire, sizeof(blockWire), &block));
    assert(!bep_encode_installed(wire, sizeof(wire), "share", NULL, 0, 1));
    file.version_len = BEP_VERSION_MAX + 1;
    assert(!bep_encode_installed(wire, sizeof(wire), "share", &file, 0, 1));
    file.version_len = 6;
    memset(file.name, 'a', sizeof(file.name));
    assert(!bep_encode_installed(wire, sizeof(wire), "share", &file, 0, 1));
}

static void test_versions(void)
{
    BepFile empty = {0}, first = {0}, edited, concurrent;
    assert(bep_version_advance(&first, local, 100));
    assert(first.modified_by == UINT64_C(0x0100000000000000));
    assert(bep_version_compare(&first, &empty) == BEP_VERSION_NEWER);
    edited = first;
    assert(bep_version_advance(&edited, local, 50));
    assert(bep_version_compare(&first, &edited) == BEP_VERSION_OLDER);
    concurrent = first;
    assert(bep_version_advance(&concurrent, peer, 102));
    assert(bep_version_compare(&edited, &concurrent) == BEP_VERSION_CONCURRENT);
    assert(bep_version_edit_conflicts(&first, &concurrent, local));
    assert(bep_version_edit_conflicts(&empty, &first, peer));
    assert(!bep_version_edit_conflicts(&first, &edited, local));
    assert(!bep_version_edit_conflicts(&edited, &concurrent, local));
    assert(!bep_version_edit_conflicts(&concurrent, &first, local));
    assert(!bep_version_edit_conflicts(&first, &first, local));
    assert(bep_version_advance(&edited, peer, 102));
    assert(bep_version_compare(&edited, &concurrent) == BEP_VERSION_NEWER);
    assert(bep_version_advance(&concurrent, local, 101));
    assert(bep_version_compare(&edited, &concurrent) == BEP_VERSION_EQUAL);
    assert(edited.version_len == concurrent.version_len);
    assert(!memcmp(edited.version, concurrent.version, edited.version_len));
    --concurrent.version_len;
    assert(bep_version_compare(&edited, &concurrent) == BEP_VERSION_INVALID);
    assert(!bep_version_edit_conflicts(&first, &concurrent, local));
    assert(!bep_version_advance(&concurrent, local, 200));
}

int main(void)
{
    test_cluster();
    test_installed_index();
    test_versions();
    test_frames();
    test_pipelined_requests();
    test_malformed();
    test_lz4();
    test_largest_block();
    puts("BEP tests passed");
    return 0;
}
