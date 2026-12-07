#include "status_broker.h"

#include "UI/overlay.h"
#include "UI/screens/controls.h"
#include "UI/screens/status.h"

void status_notify(uint8_t update_types) {
    uint8_t status_bits = 0;
    if ((update_types & STATUS_NOTIFY_COOLING) != 0) {
        status_bits |= STATUS_UPDATE_PROBE_COOLING;
    }
    if ((update_types & STATUS_NOTIFY_LIDS) != 0) {
        status_bits |= STATUS_UPDATE_PROBE_LIDS;
    }
    if ((update_types & STATUS_NOTIFY_FLAME_SENSOR) != 0) {
        status_bits |= STATUS_UPDATE_PROBE_FLAME_SENSOR;
    }
    if ((update_types & STATUS_NOTIFY_GRBL_REPORT) != 0) {
        status_bits |= STATUS_UPDATE_GRBL_REPORT;
    }
    if ((update_types & STATUS_NOTIFY_UART) != 0) {
        status_bits |= STATUS_UPDATE_UART;
    }
    if (status_bits != 0) {
        ui_status_notify_update(status_bits);
    }

    if ((update_types & STATUS_NOTIFY_GRBL_CONTROLS) != 0) {
        ui_controls_notify_update(CONTROLS_UPDATE_GRBL_REPORT);
    }
}

void status_notify_flash(StatusFlashLevel level, const char *message) {
    FlashLevel flash_level = FLASH_LEVEL_INFO;
    switch (level) {
    case STATUS_FLASH_SUCCESS:
        flash_level = FLASH_LEVEL_SUCCESS;
        break;
    case STATUS_FLASH_INFO:
        flash_level = FLASH_LEVEL_INFO;
        break;
    case STATUS_FLASH_WARNING:
        flash_level = FLASH_LEVEL_WARNING;
        break;
    case STATUS_FLASH_DANGER:
        flash_level = FLASH_LEVEL_DANGER;
        break;
    }

    ui_overlay_add_flash_message(flash_level, message);
}

void status_forward_grbl_line(const char *line) { (void)line; }
