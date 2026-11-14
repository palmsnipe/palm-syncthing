#ifndef PALMSYNCTHING_QR_ARMLET_H
#define PALMSYNCTHING_QR_ARMLET_H

#include <stdint.h>
#include "vendor/qrcodegen/qrcodegen.h"

#define DEVICE_QR_VERSION 4
#define DEVICE_QR_ID_BYTES 64
#define DEVICE_QR_BYTES qrcodegen_BUFFER_LEN_FOR_VERSION(DEVICE_QR_VERSION)

/* Byte fields have the same layout under the ARM and 68K ABIs. */
typedef struct {
    char id[DEVICE_QR_ID_BYTES];
    uint8_t qr[DEVICE_QR_BYTES];
} DeviceQrRequest;

#endif
