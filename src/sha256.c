#include "sha256.h"

static const uint32_t roundConstants[64] = {
    0x428a2f98UL, 0x71374491UL, 0xb5c0fbcfUL, 0xe9b5dba5UL,
    0x3956c25bUL, 0x59f111f1UL, 0x923f82a4UL, 0xab1c5ed5UL,
    0xd807aa98UL, 0x12835b01UL, 0x243185beUL, 0x550c7dc3UL,
    0x72be5d74UL, 0x80deb1feUL, 0x9bdc06a7UL, 0xc19bf174UL,
    0xe49b69c1UL, 0xefbe4786UL, 0x0fc19dc6UL, 0x240ca1ccUL,
    0x2de92c6fUL, 0x4a7484aaUL, 0x5cb0a9dcUL, 0x76f988daUL,
    0x983e5152UL, 0xa831c66dUL, 0xb00327c8UL, 0xbf597fc7UL,
    0xc6e00bf3UL, 0xd5a79147UL, 0x06ca6351UL, 0x14292967UL,
    0x27b70a85UL, 0x2e1b2138UL, 0x4d2c6dfcUL, 0x53380d13UL,
    0x650a7354UL, 0x766a0abbUL, 0x81c2c92eUL, 0x92722c85UL,
    0xa2bfe8a1UL, 0xa81a664bUL, 0xc24b8b70UL, 0xc76c51a3UL,
    0xd192e819UL, 0xd6990624UL, 0xf40e3585UL, 0x106aa070UL,
    0x19a4c116UL, 0x1e376c08UL, 0x2748774cUL, 0x34b0bcb5UL,
    0x391c0cb3UL, 0x4ed8aa4aUL, 0x5b9cca4fUL, 0x682e6ff3UL,
    0x748f82eeUL, 0x78a5636fUL, 0x84c87814UL, 0x8cc70208UL,
    0x90befffaUL, 0xa4506cebUL, 0xbef9a3f7UL, 0xc67178f2UL
};

static uint32_t rotate_right(uint32_t word, unsigned bits)
{
    return (word >> bits) | (word << (32 - bits));
}

static uint32_t get_u32(const uint8_t bytes[4])
{
    return (uint32_t)bytes[0] << 24 | (uint32_t)bytes[1] << 16 |
           (uint32_t)bytes[2] << 8 | (uint32_t)bytes[3];
}

static void put_u32(uint8_t bytes[4], uint32_t value)
{
    bytes[0] = (uint8_t)(value >> 24);
    bytes[1] = (uint8_t)(value >> 16);
    bytes[2] = (uint8_t)(value >> 8);
    bytes[3] = (uint8_t)value;
}

#ifdef PALMSYNCTHING_SHA256_ARMLET
typedef uint32_t __attribute__((may_alias)) LoadWord;

static void load_words(uint32_t words[16], const uint8_t input[64])
{
    /* ARMv4 word loads need four-byte alignment. Shared buffers may be unaligned. */
    if ((uintptr_t)input & 3) {
        for (unsigned i = 0; i < 16; ++i) words[i] = get_u32(input + i * 4);
    } else {
        const LoadWord *source = (const void *)input;
        for (unsigned i = 0; i < 16; ++i) words[i] = __builtin_bswap32(source[i]);
    }
}
#endif

#if defined(PALMSYNCTHING_SHA256_ARMLET) || defined(PALMSYNCTHING_SHA256_TEST_UNROLLED)
/* Each caller supplies a constant slot, so the ring offsets fold away. */
static inline __attribute__((always_inline)) uint32_t next_word(uint32_t words[16],
                                                                 unsigned slot)
{
    uint32_t x = words[(slot + 1) & 15];
    uint32_t y = words[(slot + 14) & 15];
    uint32_t smallX = rotate_right(x, 7) ^ rotate_right(x, 18) ^ (x >> 3);
    uint32_t smallY = rotate_right(y, 17) ^ rotate_right(y, 19) ^ (y >> 10);
    return words[slot] += smallX + words[(slot + 9) & 15] + smallY;
}

/* Rotate the argument names through eight rounds, so ARM can keep the
 * working state in registers instead of shuffling it after every round. */
#define ROUND(a, b, c, d, e, f, g, h, w, k) do { \
    uint32_t choose = (g) ^ ((e) & ((f) ^ (g))); \
    uint32_t majority = ((a) & (b)) | ((c) & ((a) | (b))); \
    uint32_t sumA = rotate_right(a, 2) ^ rotate_right(a, 13) ^ rotate_right(a, 22); \
    uint32_t sumE = rotate_right(e, 6) ^ rotate_right(e, 11) ^ rotate_right(e, 25); \
    uint32_t t = (h) + sumE + choose + (k) + (w); \
    (d) += t; \
    (h) = t + sumA + majority; \
} while (0)

#define ROUND8(word, start) do { \
    ROUND(a, b, c, d, e, f, g, h, word((start) + 0), k[0]); \
    ROUND(h, a, b, c, d, e, f, g, word((start) + 1), k[1]); \
    ROUND(g, h, a, b, c, d, e, f, word((start) + 2), k[2]); \
    ROUND(f, g, h, a, b, c, d, e, word((start) + 3), k[3]); \
    ROUND(e, f, g, h, a, b, c, d, word((start) + 4), k[4]); \
    ROUND(d, e, f, g, h, a, b, c, word((start) + 5), k[5]); \
    ROUND(c, d, e, f, g, h, a, b, word((start) + 6), k[6]); \
    ROUND(b, c, d, e, f, g, h, a, word((start) + 7), k[7]); \
    k += 8; \
} while (0)

static void transform(uint32_t state[8], const uint8_t input[64])
{
    uint32_t words[16];
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
    const uint32_t *k = roundConstants;

#ifdef PALMSYNCTHING_SHA256_ARMLET
    load_words(words, input);
#else
    for (unsigned i = 0; i < 16; ++i) words[i] = get_u32(input + i * 4);
#endif
#define LOAD_WORD(i) words[i]
#define EXPAND_WORD(i) next_word(words, i)
    ROUND8(LOAD_WORD, 0);
    ROUND8(LOAD_WORD, 8);
    do {
        ROUND8(EXPAND_WORD, 0);
        ROUND8(EXPAND_WORD, 8);
    } while (k < roundConstants + 64);
#undef EXPAND_WORD
#undef LOAD_WORD

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}
#ifdef PALMSYNCTHING_SHA256_ARMLET
/* The schedule and round constants depend only on the input block. Build
 * their sums once, then apply the same rounds to each independent state. */
static void prepare_rounds(uint32_t rounds[64], const uint8_t input[64])
{
    load_words(rounds, input);
    for (unsigned i = 16; i < 64; ++i) {
        uint32_t x = rounds[i - 15], y = rounds[i - 2];
        uint32_t smallX = rotate_right(x, 7) ^ rotate_right(x, 18) ^ (x >> 3);
        uint32_t smallY = rotate_right(y, 17) ^ rotate_right(y, 19) ^ (y >> 10);
        uint32_t oldest = rounds[i - 16];
        rounds[i] = oldest + smallX + rounds[i - 7] + smallY;
        /* This was the last expansion step that reads the oldest word.
         * Fold in its constant while its value is still in a register. */
        rounds[i - 16] = oldest + roundConstants[i - 16];
    }
    for (unsigned i = 48; i < 64; ++i) rounds[i] += roundConstants[i];
}

static __attribute__((noinline)) void apply_rounds(uint32_t state[8],
                                                    const uint32_t rounds[64])
{
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
    for (const uint32_t *w = rounds; w < rounds + 64; w += 8) {
        ROUND(a, b, c, d, e, f, g, h, w[0], 0);
        ROUND(h, a, b, c, d, e, f, g, w[1], 0);
        ROUND(g, h, a, b, c, d, e, f, w[2], 0);
        ROUND(f, g, h, a, b, c, d, e, w[3], 0);
        ROUND(e, f, g, h, a, b, c, d, w[4], 0);
        ROUND(d, e, f, g, h, a, b, c, w[5], 0);
        ROUND(c, d, e, f, g, h, a, b, w[6], 0);
        ROUND(b, c, d, e, f, g, h, a, w[7], 0);
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}
#endif
#undef ROUND8
#undef ROUND
#else
static void transform(uint32_t state[8], const uint8_t input[64])
{
    uint32_t words[16];
    uint32_t a = state[0], b = state[1];
    uint32_t c = state[2], d = state[3];
    uint32_t e = state[4], f = state[5];
    uint32_t g = state[6], h = state[7];
    unsigned i;

    for (i = 0; i < 64; ++i) {
        uint32_t choose = (e & f) ^ (~e & g);
        uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
        uint32_t sumA = rotate_right(a, 2) ^ rotate_right(a, 13) ^ rotate_right(a, 22);
        uint32_t sumE = rotate_right(e, 6) ^ rotate_right(e, 11) ^ rotate_right(e, 25);
        uint32_t first;

        if (i < 16) {
            words[i] = get_u32(input + i * 4);
        } else {
            uint32_t x = words[(i - 15) & 15];
            uint32_t y = words[(i - 2) & 15];
            uint32_t smallX = rotate_right(x, 7) ^ rotate_right(x, 18) ^ (x >> 3);
            uint32_t smallY = rotate_right(y, 17) ^ rotate_right(y, 19) ^ (y >> 10);
            words[i & 15] += smallX + words[(i - 7) & 15] + smallY;
        }

        first = h + sumE + choose + roundConstants[i] + words[i & 15];
        h = g;
        g = f;
        f = e;
        e = d + first;
        d = c;
        c = b;
        b = a;
        a = first + sumA + majority;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}
#endif

#ifdef PALMSYNCTHING_SHA256_ARMLET
/* Big-endian request words: input address, block count (with the pair flag),
 * optional prefix block addresses, then one or two chaining states.
 * A digest request instead carries a flagged byte count and an output address. */
uint32_t __attribute__((section(".text.entry")))
sha256_armlet_entry(const void *emulator, uint8_t *request, const void *callback)
{
    (void)emulator;
    (void)callback;
    const uint8_t *input = (const uint8_t *)(uintptr_t)get_u32(request);
    uint32_t blocks = get_u32(request + 4);
    if (blocks & SHA256_ARMLET_DIGEST) {
        Sha256 hash;
        sha256_init(&hash);
        uint32_t length = blocks & ~SHA256_ARMLET_DIGEST;
        /* Compress full blocks in place and buffer only the tail for padding. */
        hash.byteCountLow = length & ~63U;
        while (length >= 64) {
            transform(hash.state, input);
            input += 64;
            length -= 64;
        }
        sha256_update(&hash, input, length);
        sha256_final(&hash, (uint8_t *)(uintptr_t)get_u32(request + 8));
        return 1;
    }
    const uint8_t *prefix = (const uint8_t *)(uintptr_t)get_u32(request + 8);
    uint32_t state[8];
    for (unsigned i = 0; i < 8; ++i)
        state[i] = get_u32(request + 16 + i * 4);
    if (blocks & SHA256_ARMLET_PAIR) {
        uint32_t other[8], rounds[64];
        blocks &= ~SHA256_ARMLET_PAIR;
        for (unsigned i = 0; i < 8; ++i)
            other[i] = get_u32(request + 48 + i * 4);
        if (prefix) {
            const uint8_t *otherPrefix = (const uint8_t *)(uintptr_t)get_u32(request + 12);
            if (prefix == otherPrefix) {
                prepare_rounds(rounds, prefix);
                apply_rounds(state, rounds);
                apply_rounds(other, rounds);
            } else {
                transform(state, prefix);
                transform(other, otherPrefix);
            }
        }
        while (blocks--) {
            prepare_rounds(rounds, input);
            apply_rounds(state, rounds);
            apply_rounds(other, rounds);
            input += 64;
        }
        for (unsigned i = 0; i < 8; ++i) {
            put_u32(request + 16 + i * 4, state[i]);
            put_u32(request + 48 + i * 4, other[i]);
        }
        return 1;
    }
    if (prefix) transform(state, prefix);
    while (blocks--) {
        transform(state, input);
        input += 64;
    }
    for (unsigned i = 0; i < 8; ++i)
        put_u32(request + 16 + i * 4, state[i]);
    return 1;
}
#endif

void sha256_init(Sha256 *hash)
{
    hash->state[0] = 0x6a09e667UL;
    hash->state[1] = 0xbb67ae85UL;
    hash->state[2] = 0x3c6ef372UL;
    hash->state[3] = 0xa54ff53aUL;
    hash->state[4] = 0x510e527fUL;
    hash->state[5] = 0x9b05688cUL;
    hash->state[6] = 0x1f83d9abUL;
    hash->state[7] = 0x5be0cd19UL;
    hash->byteCountLow = 0;
    hash->byteCountHigh = 0;
    hash->buffered = 0;
}

void sha256_update(Sha256 *hash, const void *data, size_t length)
{
    const uint8_t *input = data;

    while (length != 0) {
        unsigned count = 64 - hash->buffered;
        unsigned i;
        if (length < count) count = (unsigned)length;
        for (i = 0; i < count; ++i) hash->buffer[hash->buffered + i] = input[i];

        hash->buffered += count;
        hash->byteCountLow += count;
        if (hash->byteCountLow < count) ++hash->byteCountHigh;
        input += count;
        length -= count;

        if (hash->buffered == 64) {
            transform(hash->state, hash->buffer);
            hash->buffered = 0;
        }
    }
}

void sha256_final(Sha256 *hash, uint8_t digest[32])
{
    unsigned i;
    hash->buffer[hash->buffered++] = 0x80;
    if (hash->buffered > 56) {
        while (hash->buffered < 64) hash->buffer[hash->buffered++] = 0;
        transform(hash->state, hash->buffer);
        hash->buffered = 0;
    }
    while (hash->buffered < 56) hash->buffer[hash->buffered++] = 0;
    put_u32(hash->buffer + 56, (hash->byteCountHigh << 3) | (hash->byteCountLow >> 29));
    put_u32(hash->buffer + 60, hash->byteCountLow << 3);
    transform(hash->state, hash->buffer);
    for (i = 0; i < 8; ++i) put_u32(digest + 4 * i, hash->state[i]);
}
