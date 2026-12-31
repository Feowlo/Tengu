/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * EglantinePS5 - What the app (sensors.cpp) and its sensor helper (sensor_helper.c) say to each
 * other, over the connection the console's ELF loader hands to the helper.
 *
 * The console refuses an app the temperatures, the power draw and the fan, so the helper reads them.
 *   app     SENSOR_HELLO with its final zero, then one byte a second: "still wanted"
 *   helper  one struct sensor_record a second
 * The helper exits when the connection closes, or SENSOR_SILENT_MS after the app's last byte.
 */
#ifndef EGLANTINE_SENSOR_PROTOCOL_H
#define EGLANTINE_SENSOR_PROTOCOL_H

#include <stdint.h>

#define SENSOR_HELLO "EGSENS1" /* with its final zero: 8 bytes */
#define SENSOR_HELLO_SIZE 8
#define SENSOR_MAGIC 0x31534745u /* "EGS1" */
#define SENSOR_SILENT_MS 4000

/* Both ends are on the console: its own byte order. -1: not known. */
struct sensor_record
{
    uint32_t magic;
    int32_t cpu;        /* C */
    int32_t chip;       /* C: the hottest of the six */
    int32_t milliwatts; /* the chip as a whole */
    int32_t duty;       /* the fan, 0-255 */
    int32_t mhz;        /* the processor's clock */
};

#endif
