#ifndef STATUS_BROKER_H
#define STATUS_BROKER_H

#include <stdint.h>

typedef enum {
    STATUS_NOTIFY_COOLING = 1 << 0,
    STATUS_NOTIFY_LIDS = 1 << 1,
    STATUS_NOTIFY_FLAME_SENSOR = 1 << 2,
    STATUS_NOTIFY_GRBL_REPORT = 1 << 3,
    STATUS_NOTIFY_GRBL_CONTROLS = 1 << 4,
    STATUS_NOTIFY_UART = 1 << 5,
} StatusNotify;

typedef enum {
    STATUS_FLASH_SUCCESS,
    STATUS_FLASH_INFO,
    STATUS_FLASH_WARNING,
    STATUS_FLASH_DANGER,
} StatusFlashLevel;

void status_notify(uint8_t update_types);
void status_notify_flash(StatusFlashLevel level, const char *message);
void status_forward_grbl_line(const char *line);

#endif
