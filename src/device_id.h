#ifndef DEVICE_ID_H
#define DEVICE_ID_H

#include <stdbool.h>
#include <stdint.h>

#define DEVICE_ID_TEXT_SIZE 64

void device_id_format(const uint8_t digest[32], char text[DEVICE_ID_TEXT_SIZE]);
bool device_id_parse(const char *text, uint8_t digest[32]);

#endif
