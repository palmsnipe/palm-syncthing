#include "device_id.h"

#include <assert.h>
#include <string.h>

int main(void)
{
    const char *example =
        "P56IOI7-MZJNU2Y-IQGDREY-DM2MGTI-MGL3BXN-PQ6W5BM-TBBZ4TJ-XZWICQ2";
    uint8_t digest[32], check[32];
    char output[DEVICE_ID_TEXT_SIZE];
    assert(device_id_parse(example, digest));
    device_id_format(digest, output);
    assert(strcmp(example, output) == 0);
    assert(device_id_parse(output, check));
    assert(memcmp(digest, check, sizeof(digest)) == 0);
    output[0] = 'A';
    assert(!device_id_parse(output, check));
    assert(!device_id_parse("garbled", check));
    for (unsigned i = 0; i < 32; ++i) digest[i] = (uint8_t)i;
    device_id_format(digest, output);
    assert(device_id_parse(output, check));
    assert(memcmp(digest, check, sizeof(digest)) == 0);
    return 0;
}
