#include "status_broker.h"

#include "Headless/headless_serial.h"

void status_notify(uint8_t update_types) {
    uint8_t headless_bits = 0;
    const uint8_t status_bits =
        STATUS_NOTIFY_COOLING | STATUS_NOTIFY_LIDS | STATUS_NOTIFY_FLAME_SENSOR | STATUS_NOTIFY_UART;
    if ((update_types & status_bits) != 0) {
        headless_bits |= HEADLESS_UPDATE_STATUS;
    }
    if ((update_types & (STATUS_NOTIFY_GRBL_REPORT | STATUS_NOTIFY_GRBL_CONTROLS)) != 0) {
        headless_bits |= HEADLESS_UPDATE_GRBL_REPORT;
    }
    if (headless_bits != 0) {
        headless_notify_update(headless_bits);
    }
}

void status_notify_flash(StatusFlashLevel level, const char *message) {
    (void)level;
    (void)message;
}

void status_forward_grbl_line(const char *line) { headless_send_grbl_message(line); }
