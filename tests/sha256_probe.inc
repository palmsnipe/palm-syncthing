/* Compare the ARM bridge and its fallback to the portable implementation.
 * Use differing prefixes, then a shared unaligned suffix. The first call
 * must finish two distinct buffered blocks before sharing the schedule. */
static UInt16 __attribute__((noinline)) check_sha256(const PalmSha256 *native)
{
    static const UInt16 tails[] = {0, 1, 55, 56, 63};
    PalmSha256 fallback = {0};
    UInt8 data[256], actual[32], expected[32];
    for (UInt16 i = 0; i < sizeof(data); ++i) data[i] = (UInt8)(i * 17 + 5);
    for (UInt16 test = 0; test < sizeof(tails) / sizeof(tails[0]); ++test) {
        const UInt16 length = 128 + tails[test];
        for (UInt16 mode = 0; mode < 2; ++mode) {
            const PalmSha256 *engine = mode ? &fallback : native;
            Sha256 hashes[2];
            for (UInt16 i = 0; i < 2; ++i) {
                sha256_init(&hashes[i]);
                sha256_update(&hashes[i], data + i, 13);
            }
            palm_sha256_update_pair(engine, &hashes[0], &hashes[1], data + 16, length - 13);
            for (UInt16 i = 0; i < 2; ++i) {
                Sha256 reference;
                sha256_init(&reference);
                sha256_update(&reference, data + i, 13);
                sha256_update(&reference, data + 16, length - 13);
                /* Exercise carry into the high word of the bit length. */
                if (i) {
                    reference.byteCountLow |= 0xe0000000UL;
                    reference.byteCountHigh = 1;
                    hashes[i].byteCountLow |= 0xe0000000UL;
                    hashes[i].byteCountHigh = 1;
                }
                sha256_final(&reference, expected);
                palm_sha256_final(engine, &hashes[i], actual);
                if (MemCmp(actual, expected, 32)) return 280 + mode * 5 + test;
            }
        }
    }
    return 0;
}
