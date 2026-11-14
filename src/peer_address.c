#include "peer_address.h"

#define DEFAULT_PORT 22000

static bool ReadNumber(const char **cursor, uint32_t max, uint32_t *value)
{
    const char *p = *cursor;
    uint32_t number = 0;
    if (*p < '0' || *p > '9') return false;
    do {
        number = number * 10 + (uint32_t)(*p++ - '0');
        if (number > max) return false;
    } while (*p >= '0' && *p <= '9');
    *cursor = p;
    *value = number;
    return true;
}

bool peer_parse_address(const char *input, uint32_t *address, uint16_t *port)
{
    uint32_t result = 0, n;
    for (uint16_t i = 0; i < 4; ++i) {
        if (i && *input++ != '.') return false;
        if (!ReadNumber(&input, 255, &n)) return false;
        result = (result << 8) | n;
    }
    n = DEFAULT_PORT;
    if (*input == ':') {
        ++input;
        if (!ReadNumber(&input, 65535, &n)) return false;
    }
    if (*input || !n || !result || result >= 0xe0000000UL) return false;
    *address = result;
    *port = (uint16_t)n;
    return true;
}

static char *AppendDecimal(char *out, unsigned value)
{
    char digits[5];
    unsigned count = 0;
    do {
        digits[count++] = (char)('0' + value % 10);
        value /= 10;
    } while (value);
    while (count) *out++ = digits[--count];
    return out;
}

void peer_format_address(uint32_t address, uint16_t port, char out[PEER_ADDRESS_SIZE])
{
    for (unsigned shift = 24;; shift -= 8) {
        out = AppendDecimal(out, (unsigned)((address >> shift) & 255));
        if (!shift) break;
        *out++ = '.';
    }
    if (port) {
        *out++ = ':';
        out = AppendDecimal(out, port);
    }
    *out = 0;
}
