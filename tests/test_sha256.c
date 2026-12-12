#include "sha256.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void check_digest(Sha256 *hash, const char *expected)
{
    uint8_t bytes[32];
    char hex[65];
    sha256_final(hash, bytes);
    for (size_t i = 0; i < sizeof(bytes); ++i)
        snprintf(hex + i * 2, 3, "%02x", (unsigned)bytes[i]);
    assert(strcmp(hex, expected) == 0);
}

int main(void)
{
    Sha256 hash;
    unsigned char input[100];

    sha256_init(&hash);
    check_digest(&hash, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");

    sha256_init(&hash);
    sha256_update(&hash, "a", 1);
    sha256_update(&hash, "bc", 2);
    check_digest(&hash, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    sha256_init(&hash);
    sha256_update(&hash, "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", 56);
    check_digest(&hash, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");

    /* The extra byte forces a second padding block after one full block. */
    uint8_t pattern[120];
    for (size_t i = 0; i < sizeof(pattern); ++i) pattern[i] = (uint8_t)(17 * i + 5);
    sha256_init(&hash);
    sha256_update(&hash, pattern, 13);
    sha256_update(&hash, pattern + 13, 106);
    Sha256 longer = hash;
    check_digest(&hash, "8a44517acea82bad7e3a9ea18662cdadc70be06baae5cbeab0ecdf006c745e8d");
    sha256_update(&longer, pattern + 119, 1);
    check_digest(&longer, "84f8fc7c98037227c4d546459092764aa08c6fcc5e3282d2762809ae1fe01861");

    memset(input, 'a', sizeof(input));
    sha256_init(&hash);
    for (int i = 0; i < 10000; ++i) sha256_update(&hash, input, sizeof(input));
    check_digest(&hash, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
    return 0;
}
