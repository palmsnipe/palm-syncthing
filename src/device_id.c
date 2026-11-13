#include "device_id.h"

static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";

static char check_digit(const char *group)
{
    unsigned sum = 0;
    for (unsigned i = 0; i < 13; ++i) {
        unsigned value = 0;
        while (alphabet[value] != group[i]) ++value;
        value *= (i & 1) == 0 ? 1 : 2;
        sum += value / 32 + value % 32;
    }
    return alphabet[(32 - (sum % 32)) % 32];
}

void device_id_format(const uint8_t digest[32], char text[DEVICE_ID_TEXT_SIZE])
{
    char groups[56];
    unsigned from = 0, to = 0, bits = 0;
    uint16_t accumulator = 0;
    for (unsigned i = 0; i < 52; ++i) {
        if (bits < 5) {
            accumulator = (uint16_t)(accumulator << 8);
            if (from < 32) accumulator |= digest[from++];
            bits += 8;
        }
        bits -= 5;
        groups[to++] = alphabet[(accumulator >> bits) & 31];
        if (i % 13 == 12) {
            groups[to] = check_digit(groups + to - 13);
            ++to;
        }
    }

    to = 0;
    for (unsigned i = 0; i < 56; ++i) {
        if (i && i % 7 == 0) text[to++] = '-';
        text[to++] = groups[i];
    }
    text[to] = 0;
}

bool device_id_parse(const char *text, uint8_t digest[32])
{
    char groups[56];
    unsigned count = 0, out = 0, bits = 0;
    uint16_t accumulator = 0;
    uint8_t nonzero = 0;
    while (*text) {
        char ch = *text++;
        unsigned value = 0;
        if (ch == '-' || ch == ' ' || ch == '\n' || ch == '\r' || ch == '\t')
            continue;
        if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
        while (alphabet[value] && alphabet[value] != ch) ++value;
        if (value == 32 || count == sizeof(groups)) return false;
        groups[count++] = ch;
    }
    if (count != sizeof(groups)) return false;

    for (unsigned i = 0; i < count; ++i) {
        if (i % 14 == 13) {
            if (groups[i] != check_digit(groups + i - 13)) return false;
            continue;
        }
        unsigned value = 0;
        while (alphabet[value] != groups[i]) ++value;
        accumulator = (uint16_t)((accumulator << 5) | value);
        bits += 5;
        if (bits >= 8) {
            bits -= 8;
            digest[out] = (uint8_t)(accumulator >> bits);
            nonzero |= digest[out++];
        }
    }
    return out == 32 && (accumulator & 15) == 0 && nonzero != 0;
}
