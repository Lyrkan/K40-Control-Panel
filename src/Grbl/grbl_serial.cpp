#include <Arduino.h>
#include <string.h>
#include <sys/fcntl.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

#include "esp_vfs_dev.h"
#include "driver/uart.h"

#include "Grbl/grbl_parser.h"
#include "Grbl/grbl_serial.h"
#include "macros.h"
#include "queues.h"
#include "settings.h"
#include "tasks.h"

#if HAS_DISPLAY
#include "UI/overlay.h"
#include "UI/screens/status.h"
#else
#include "Headless/headless_serial.h"
#endif

static GrblSerialStatus grbl_serial_status = GRBL_SERIAL_STATUS_DISCONNECTED;
static SemaphoreHandle_t grbl_serial_status_mutex = xSemaphoreCreateMutex();
static QueueHandle_t grbl_tx_msg_queue = xQueueCreate(GRBL_TX_QUEUE_SIZE, sizeof(GrblCommand));

// A FluidNC line is one UART burst. A gap this long means the line was cut.
static const uint32_t GRBL_RX_PARTIAL_LINE_TIMEOUT_MS = 200;
// Bound how long TX waits for a late ok/error after a command times out so a
// lost response cannot stall subsequent commands indefinitely.
static const uint32_t GRBL_ACK_DISCARD_TIMEOUT_MS = 2000;

// One command is in flight. Its ok/error must not complete a later command,
// and an ok that follows ALARM: for that command is a failure (failed $H).
typedef enum {
    GRBL_ACK_IDLE = 0,
    GRBL_ACK_WAITING,
    GRBL_ACK_DISCARD,
} GrblAckPhase;

static SemaphoreHandle_t grbl_ack_mutex = xSemaphoreCreateMutex();
static GrblAckPhase grbl_ack_phase = GRBL_ACK_IDLE;
static bool grbl_ack_saw_alarm = false;
static TickType_t grbl_ack_discard_since = 0;

static void grbl_ack_notify(uint32_t value) {
    if (grbl_tx_task_handle != NULL) {
        xTaskNotifyIndexed(grbl_tx_task_handle, GRBL_TASK_NOTIFY_ACK_INDEX, value, eSetValueWithOverwrite);
    }
}

static void grbl_ack_force_idle() {
    TAKE_MUTEX(grbl_ack_mutex)
    grbl_ack_phase = GRBL_ACK_IDLE;
    grbl_ack_saw_alarm = false;
    xTaskNotifyStateClearIndexed(NULL, GRBL_TASK_NOTIFY_ACK_INDEX);
    RELEASE_MUTEX(grbl_ack_mutex)
}

static void grbl_ack_begin_wait() {
    // Clear any stale notification before publishing WAITING, so a response
    // that arrives afterwards cannot be wiped and cannot belong to the previous command.
    TAKE_MUTEX(grbl_ack_mutex)
    xTaskNotifyStateClearIndexed(NULL, GRBL_TASK_NOTIFY_ACK_INDEX);
    grbl_ack_saw_alarm = false;
    grbl_ack_phase = GRBL_ACK_WAITING;
    RELEASE_MUTEX(grbl_ack_mutex)
}

static void grbl_ack_abandon() {
    TAKE_MUTEX(grbl_ack_mutex)
    if (grbl_ack_phase == GRBL_ACK_WAITING) {
        xTaskNotifyStateClearIndexed(NULL, GRBL_TASK_NOTIFY_ACK_INDEX);
        grbl_ack_phase = GRBL_ACK_DISCARD;
        grbl_ack_discard_since = xTaskGetTickCount();
    }
    grbl_ack_saw_alarm = false;
    RELEASE_MUTEX(grbl_ack_mutex)
}

static void grbl_ack_wait_for_discard() {
    const TickType_t timeout_ticks = pdMS_TO_TICKS(GRBL_ACK_DISCARD_TIMEOUT_MS);
    TickType_t discard_since = 0;

    TAKE_MUTEX(grbl_ack_mutex)
    if (grbl_ack_phase != GRBL_ACK_DISCARD) {
        RELEASE_MUTEX(grbl_ack_mutex)
        return;
    }
    discard_since = grbl_ack_discard_since;
    RELEASE_MUTEX(grbl_ack_mutex)

    TickType_t elapsed = xTaskGetTickCount() - discard_since;
    if (elapsed < timeout_ticks) {
        log_w("Waiting for the timed-out Grbl response before sending the next command");
        uint32_t ignored_value;
        xTaskNotifyWaitIndexed(
            GRBL_TASK_NOTIFY_ACK_INDEX,
            0x00,
            ULONG_MAX,
            &ignored_value,
            timeout_ticks - elapsed);
    }

    bool timed_out = false;
    TAKE_MUTEX(grbl_ack_mutex)
    if (grbl_ack_phase == GRBL_ACK_DISCARD) {
        grbl_ack_phase = GRBL_ACK_IDLE;
        grbl_ack_saw_alarm = false;
        timed_out = true;
    }
    RELEASE_MUTEX(grbl_ack_mutex)

    if (timed_out) {
        log_w(
            "Timed-out Grbl response did not arrive after %lu ms, resuming TX",
            (unsigned long)GRBL_ACK_DISCARD_TIMEOUT_MS);
    }
}

void grbl_ack_rx_result(bool is_error) {
    TAKE_MUTEX(grbl_ack_mutex)
    if (grbl_ack_phase == GRBL_ACK_DISCARD) {
        grbl_ack_phase = GRBL_ACK_IDLE;
        grbl_ack_saw_alarm = false;
        grbl_ack_notify(GRBL_TASK_NOTIFY_ACK_ERROR);
    } else if (grbl_ack_phase == GRBL_ACK_WAITING) {
        uint32_t value = (is_error || grbl_ack_saw_alarm) ? GRBL_TASK_NOTIFY_ACK_ERROR : GRBL_TASK_NOTIFY_ACK_SUCCESS;
        grbl_ack_phase = GRBL_ACK_IDLE;
        grbl_ack_saw_alarm = false;
        grbl_ack_notify(value);
    }
    RELEASE_MUTEX(grbl_ack_mutex)
}

void grbl_ack_rx_alarm() {
    TAKE_MUTEX(grbl_ack_mutex)
    if (grbl_ack_phase == GRBL_ACK_WAITING) {
        grbl_ack_saw_alarm = true;
    }
    RELEASE_MUTEX(grbl_ack_mutex)
}

void grbl_ack_rx_stream_reset() {
    TAKE_MUTEX(grbl_ack_mutex)
    if (grbl_ack_phase == GRBL_ACK_WAITING || grbl_ack_phase == GRBL_ACK_DISCARD) {
        grbl_ack_phase = GRBL_ACK_IDLE;
        grbl_ack_saw_alarm = false;
        grbl_ack_notify(GRBL_TASK_NOTIFY_ACK_STREAM_RESET);
    }
    RELEASE_MUTEX(grbl_ack_mutex)
}

static void grbl_rx_reset_line(char *rx_line_buffer, int *rx_line_buffer_idx, bool *rx_ignore_current_line) {
    *rx_line_buffer_idx = 0;
    rx_line_buffer[0] = '\0';
    *rx_ignore_current_line = false;
}

static void grbl_rx_task(void *param) {
    char rx_line_buffer[GRBL_MAX_LINE_LENGTH + 1] = {0};
    int rx_line_buffer_idx = 0;
    bool rx_ignore_current_line = false;

    while (true) {
        // Block until the next byte, unless a line is already open. Then a short
        // silence drops it so the following line is not appended to the fragment.
        TickType_t wait_ticks = (rx_line_buffer_idx > 0 || rx_ignore_current_line)
                                    ? pdMS_TO_TICKS(GRBL_RX_PARTIAL_LINE_TIMEOUT_MS)
                                    : portMAX_DELAY;
        uint8_t buf = 0;
        int read_bytes = uart_read_bytes(GRBL_UART_CHANNEL, &buf, 1, wait_ticks);
        if (read_bytes < 0) {
            log_e("UART RX read error");
            grbl_rx_reset_line(rx_line_buffer, &rx_line_buffer_idx, &rx_ignore_current_line);
            grbl_ack_rx_stream_reset();
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }
        if (read_bytes == 0) {
            if (rx_line_buffer_idx > 0 || rx_ignore_current_line) {
                log_w("Discarding partial Grbl line after %d ms of silence", GRBL_RX_PARTIAL_LINE_TIMEOUT_MS);
                grbl_rx_reset_line(rx_line_buffer, &rx_line_buffer_idx, &rx_ignore_current_line);
            }
            continue;
        }

        if (buf == '\n' || buf == '\r') {
            if (rx_ignore_current_line) {
                log_d("Last instruction was ignored because its size exceeded GRBL_MAX_LINE_LENGTH");
            } else {
                grbl_process_line(rx_line_buffer);
            }
            grbl_rx_reset_line(rx_line_buffer, &rx_line_buffer_idx, &rx_ignore_current_line);
            continue;
        }

        if (rx_ignore_current_line) {
            continue;
        }

        if (rx_line_buffer_idx >= GRBL_MAX_LINE_LENGTH) {
            log_e("Current buffer length exceeds GRBL_MAX_LINE_LENGTH, ignoring everything until the next line");
            rx_ignore_current_line = true;
            continue;
        }

        rx_line_buffer[rx_line_buffer_idx++] = (char)buf;
        rx_line_buffer[rx_line_buffer_idx] = '\0';
    }
}

static void grbl_tx_fail_command(GrblCommand *message) {
    if (message->callbacks.on_failure != NULL) {
        message->callbacks.on_failure();
    }
    if (message->callbacks.on_finished != NULL) {
        message->callbacks.on_finished();
    }
    free(message->buffer);
}

static int grbl_tx_drop_queued_commands() {
    int dropped_messages = 0;
    GrblCommand pending;
    while (xQueueReceive(grbl_tx_msg_queue, &pending, 0) != pdFALSE) {
        grbl_tx_fail_command(&pending);
        dropped_messages++;
    }
    return dropped_messages;
}

static void grbl_tx_task(void *param) {
    while (true) {
        grbl_set_serial_status(GRBL_SERIAL_STATUS_DISCONNECTED);

        // Schedule initial messages and then delay a bit
        // to make sure FluidNC had enough time to start
        bool initialized = false;
        grbl_send_init_commands();
        vTaskDelay(pdMS_TO_TICKS(GRBL_INIT_MESSAGES_DELAY_MS));

        grbl_set_serial_status(GRBL_SERIAL_STATUS_CONNECTING);

        int fd;
        if ((fd = open(GRBL_UART_FILE, O_WRONLY)) == -1) {
            log_e("Could not open UART in write-only mode, trying again in 2s (errno=%d)", errno);
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }

        // Responses that showed up during the startup delay were swallowed.
        // Do not block the new session on one that never arrives.
        grbl_ack_force_idle();

        GrblCommand message;
        while (true) {
            if (xQueueReceive(grbl_tx_msg_queue, &message, portMAX_DELAY) != pdTRUE) {
                log_e("Could not retrieve message from the TX queue");
                continue;
            }

            grbl_ack_wait_for_discard();

            log_d("Sending message from TX queue: %s", message.buffer);
            grbl_ack_begin_wait();
            if (write(fd, message.buffer, strnlen(message.buffer, GRBL_MAX_LINE_LENGTH + 1)) == -1) {
                log_e("Could not write buffer to serial: %d", errno);
                // Nothing was written, so no response will arrive. Do not hold the next command.
                grbl_ack_force_idle();

#if HAS_DISPLAY
                ui_overlay_add_flash_message(FLASH_LEVEL_DANGER, "An error happened when trying to send Grbl message");
#endif
                grbl_tx_fail_command(&message);
                if (!initialized) {
                    int dropped_messages = 1 + grbl_tx_drop_queued_commands();
                    log_d(
                        "Initial Grbl write failed, retrying in %d ms (%d dropped messages)",
                        GRBL_INIT_MESSAGES_DELAY_MS,
                        dropped_messages);
                    goto reset;
                }
                continue;
            }

            uint32_t ack_notification_value;
            const char *init_failure = NULL;
            if (xTaskNotifyWaitIndexed(
                    GRBL_TASK_NOTIFY_ACK_INDEX,
                    0x00,
                    ULONG_MAX,
                    &ack_notification_value,
                    pdMS_TO_TICKS(message.ack_timeout_ms)) != pdTRUE) {
                // The response may still arrive. Do not let it complete the next command.
                grbl_ack_abandon();

                if (!initialized) {
                    init_failure = "ack timed out";
                } else {
                    log_w("No ack received after %d milliseconds", message.ack_timeout_ms);

                    char flash_message[255];
                    snprintf(flash_message, ARRAY_SIZE(flash_message), "Grbl command timed-out: %s", message.buffer);
                    flash_message[strnlen(flash_message, ARRAY_SIZE(flash_message)) - 1] = '\0'; // Remove line-ending

#if HAS_DISPLAY
                    ui_overlay_add_flash_message(FLASH_LEVEL_WARNING, flash_message);
#endif
                    // Notify sender that a timeout occurred
                    if (message.callbacks.on_failure != NULL) {
                        message.callbacks.on_failure();
                    }
                }
            } else if (!initialized && ack_notification_value == GRBL_TASK_NOTIFY_ACK_STREAM_RESET) {
                // An RX failure or controller reset is not a response from FluidNC.
                init_failure = "stream reset";
            } else {
                // If we received a ack or an error for this message
                if (ack_notification_value == GRBL_TASK_NOTIFY_ACK_SUCCESS && message.callbacks.on_success != NULL) {
                    message.callbacks.on_success();
                } else if (
                    (ack_notification_value == GRBL_TASK_NOTIFY_ACK_ERROR ||
                     ack_notification_value == GRBL_TASK_NOTIFY_ACK_STREAM_RESET) &&
                    message.callbacks.on_failure != NULL) {
                    message.callbacks.on_failure();
                }
            }

            if (init_failure != NULL) {
                grbl_tx_fail_command(&message);
                int dropped_messages = 1 + grbl_tx_drop_queued_commands();
                log_d(
                    "Initial Grbl session failed (%s), retrying in %d ms (%d dropped messages)",
                    init_failure,
                    GRBL_INIT_MESSAGES_DELAY_MS,
                    dropped_messages);
                goto reset;
            }

            // Notify sender that the command has been processed (doesn't matter if it succeeded or not)
            if (message.callbacks.on_finished != NULL) {
                message.callbacks.on_finished();
            }

            free(message.buffer);

            if (!initialized) {
                initialized = true;
                grbl_set_serial_status(GRBL_SERIAL_STATUS_CONNECTED);
            }
        }

    reset:
        close(fd);
    }
}
void grbl_serial_init() {
    // Set-up UART channel/pins
    const uart_config_t uart_config = {
        .baud_rate = GRBL_UART_BAUD_RATE,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .source_clk = UART_SCLK_APB,
    };

    ESP_ERROR_CHECK(uart_param_config(GRBL_UART_CHANNEL, &uart_config));
    ESP_ERROR_CHECK(uart_set_pin(GRBL_UART_CHANNEL, PIN_GRBL_TX, PIN_GRBL_RX, -1, -1));
    ESP_ERROR_CHECK(
        uart_driver_install(GRBL_UART_CHANNEL, GRBL_UART_RX_BUFFER_SIZE, GRBL_UART_TX_BUFFER_SIZE, 0, NULL, 0));

    // Set-up VFS to use UART driver
    esp_vfs_dev_uart_use_driver(GRBL_UART_CHANNEL);

    // Start TX/RX consumers
    xTaskCreatePinnedToCore(
        grbl_rx_task,
        "grbl_rx",
        TASK_GRBL_RX_STACK_SIZE,
        NULL,
        TASK_GRBL_RX_PRIORITY,
        &grbl_rx_task_handle,
        TASK_GRBL_RX_CORE_ID);

    xTaskCreatePinnedToCore(
        grbl_tx_task,
        "grbl_tx",
        TASK_GRBL_TX_STACK_SIZE,
        NULL,
        TASK_GRBL_TX_PRIORITY,
        &grbl_tx_task_handle,
        TASK_GRBL_TX_CORE_ID);
}

GrblSerialStatus grbl_get_serial_status() {
    GrblSerialStatus serial_status;
    TAKE_MUTEX(grbl_serial_status_mutex)
    serial_status = grbl_serial_status;
    RELEASE_MUTEX(grbl_serial_status_mutex)
    return serial_status;
}

void grbl_set_serial_status(GrblSerialStatus serial_status) {
    TAKE_MUTEX(grbl_serial_status_mutex)
    grbl_serial_status = serial_status;
    RELEASE_MUTEX(grbl_serial_status_mutex)

#if HAS_DISPLAY
    ui_status_notify_update(STATUS_UPDATE_UART);
#else
    headless_notify_update(HEADLESS_UPDATE_STATUS);
#endif
}

bool grbl_send_message(const char *message, GrblCommandCallbacks callbacks, bool send_to_front) {
    if (message == nullptr) {
        log_e("Ignoring null Grbl message");
        return false;
    }

    TAKE_MUTEX(grbl_settings_mutex)
    uint32_t timeout_ms = grbl_settings.default_timeout_ms;

    // Check if this is a homing command ($H...)
    if (strncmp(message, "$H", 2) == 0) {
        timeout_ms = grbl_settings.homing_timeout_ms;
    }

    RELEASE_MUTEX(grbl_settings_mutex);

    return grbl_send_message(message, timeout_ms, callbacks, send_to_front);
}

bool grbl_send_message(
    const char *message, uint32_t ack_timeout_ms, GrblCommandCallbacks callbacks, bool send_to_front) {
    if (message == nullptr) {
        log_e("Ignoring null Grbl message");
        return false;
    }

    size_t message_length = strlen(message);
    if (message_length > GRBL_MAX_LINE_LENGTH || strcspn(message, "\r\n") != message_length) {
        log_e("Grbl message must be a single line of at most %d characters: %s", GRBL_MAX_LINE_LENGTH, message);

#if HAS_DISPLAY
        ui_overlay_add_flash_message(
            FLASH_LEVEL_WARNING,
            "A Grbl message was ignored because it was too long or contained more than one line");
#endif
        return false;
    }

    char *message_copy = (char *)malloc(sizeof(char) * (message_length + 2));
    strlcpy(message_copy, message, message_length + 1);
    message_copy[message_length] = '\n';
    message_copy[message_length + 1] = '\0';

    GrblCommand command = {
        .buffer = message_copy,
        .ack_timeout_ms = ack_timeout_ms,
        .callbacks = callbacks,
    };

    if (send_to_front) {
        log_d("Scheduling Grbl message with high priority (timeout: %dms): %s", command.ack_timeout_ms, command.buffer);
        if (xQueueSendToFront(grbl_tx_msg_queue, &command, 0) != pdTRUE) {
            log_w("TX queue seems to be full, a message was dropped");
            free(message_copy);

#if HAS_DISPLAY
            ui_overlay_add_flash_message(
                FLASH_LEVEL_WARNING,
                "A Grbl message was dropped because the TX queue seemed to be full");
#endif

            return false;
        }
    } else {
        log_d("Scheduling Grbl message with low priority (timeout: %dms): %s", command.ack_timeout_ms, command.buffer);
        if (xQueueSendToBack(grbl_tx_msg_queue, &command, 0) != pdTRUE) {
            log_w("TX queue seems to be full, a message was dropped");
            free(message_copy);

#if HAS_DISPLAY
            ui_overlay_add_flash_message(
                FLASH_LEVEL_WARNING,
                "A Grbl message was dropped because the TX queue seemed to be full");
#endif
            return false;
        }
    }

    return true;
}

bool grbl_send_init_commands() {
    log_d("Scheduling init commands (status / report interval / report format)");

    if (!grbl_send_message(GRBL_MESSAGE_STATUS, {}, true)) {
        log_e("Could not query current status");
        return false;
    }

    if (!grbl_send_message(GRBL_MESSAGE_REPORT_INTERVAL)) {
        log_e("Could not set automatic status report interval");
        return false;
    }

    if (!grbl_send_message(GRBL_MESSAGE_REPORT_FORMAT)) {
        log_e("Could not set status report format");
        return false;
    }

    return true;
}

bool grbl_send_home_command(uint8_t axis_flags, GrblCommandCallbacks callbacks) {
    log_d(
        "Sending a homing command for axis: %s%s%s",
        (axis_flags & GRBL_AXIS_X) != 0 ? "X" : "",
        (axis_flags & GRBL_AXIS_Y) != 0 ? "Y" : "",
        (axis_flags & GRBL_AXIS_Z) != 0 ? "Z" : "");

    char buffer[ARRAY_SIZE("$HXYZ")] = "$H";
    size_t len = strlen(buffer);
    if ((axis_flags & GRBL_AXIS_X) != 0) {
        buffer[len++] = 'X';
    }
    if ((axis_flags & GRBL_AXIS_Y) != 0) {
        buffer[len++] = 'Y';
    }
    if ((axis_flags & GRBL_AXIS_Z) != 0) {
        buffer[len++] = 'Z';
    }
    buffer[len] = '\0';

    return grbl_send_message(buffer, callbacks);
}

bool grbl_send_move_command(GrblMoveCommand command, GrblCommandCallbacks callbacks) {
    log_i(
        "Sending a%s move command for axis %s%s%s with coordinates (%.2f, %.2f, %.2f) at %.2fmm/s",
        command.move_mode == GRBL_MOVE_MODE_ABSOLUTE
            ? "n absolute"
            : (command.move_mode == GRBL_MOVE_MODE_RELATIVE ? " relative" : "n undefined"),
        (command.axis_flags & GRBL_AXIS_X) != 0 ? "X" : "",
        (command.axis_flags & GRBL_AXIS_Y) != 0 ? "Y" : "",
        (command.axis_flags & GRBL_AXIS_Z) != 0 ? "Z" : "",
        (command.axis_flags & GRBL_AXIS_X) != 0 ? command.x : 0,
        (command.axis_flags & GRBL_AXIS_Y) != 0 ? command.y : 0,
        (command.axis_flags & GRBL_AXIS_Z) != 0 ? command.z : 0,
        command.feed_rate);

    char buffer[ARRAY_SIZE("$J=G21 G90 F0000.0 X000.00 Y000.00 Z000.00")] = "$J=G21";
    size_t len = strlen(buffer);
    size_t remaining = ARRAY_SIZE(buffer) - len;

    // Set absolute/relative mode
    switch (command.move_mode) {
    case GRBL_MOVE_MODE_ABSOLUTE:
        len += snprintf(buffer + len, remaining, " G90");
        remaining = ARRAY_SIZE(buffer) - len;
        break;
    case GRBL_MOVE_MODE_RELATIVE:
        len += snprintf(buffer + len, remaining, " G91");
        remaining = ARRAY_SIZE(buffer) - len;
        break;
    }

    // Set feed rate
    len += snprintf(buffer + len, remaining, " F%.1f", command.feed_rate * 60);
    remaining = ARRAY_SIZE(buffer) - len;

    // Set target
    if ((command.axis_flags & GRBL_AXIS_X) != 0) {
        len += snprintf(buffer + len, remaining, " X%.2f", command.x);
        remaining = ARRAY_SIZE(buffer) - len;
    }
    if ((command.axis_flags & GRBL_AXIS_Y) != 0) {
        len += snprintf(buffer + len, remaining, " Y%.2f", command.y);
        remaining = ARRAY_SIZE(buffer) - len;
    }
    if ((command.axis_flags & GRBL_AXIS_Z) != 0) {
        len += snprintf(buffer + len, remaining, " Z%.2f", command.z);
        remaining = ARRAY_SIZE(buffer) - len;
    }

    return grbl_send_message(buffer, callbacks);
}

bool grbl_toggle_air_assist(bool enable, GrblCommandCallbacks callbacks) {
    return grbl_send_message(enable ? GRBL_MESSAGE_ENABLE_AIR_ASSIST : GRBL_MESSAGE_DISABLE_AIR_ASSIST, callbacks);
}
