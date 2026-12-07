#include <Arduino.h>
#include <sys/fcntl.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <ArduinoJson.h>

#include "esp_vfs_dev.h"
#include "driver/uart.h"

#include "Headless/headless_parser.h"
#include "Headless/headless_serial.h"
#include "machine_status.h"
#include "tasks.h"

static SemaphoreHandle_t headless_serial_status_mutex = xSemaphoreCreateMutex();
static QueueHandle_t headless_tx_msg_queue = xQueueCreate(HEADLESS_TX_QUEUE_SIZE, sizeof(char *));

// A host line is one UART burst. A gap this long means the line was cut.
static const uint32_t HEADLESS_RX_PARTIAL_LINE_TIMEOUT_MS = 200;

static StaticEventGroup_t headless_serial_event_group_static;
static EventGroupHandle_t headless_update_event_group = xEventGroupCreateStatic(&headless_serial_event_group_static);

static void headless_rx_reset_line(char *rx_line_buffer, int *rx_line_buffer_idx, bool *rx_ignore_current_line) {
    *rx_line_buffer_idx = 0;
    rx_line_buffer[0] = '\0';
    *rx_ignore_current_line = false;
}

static void headless_rx_task(void *param) {
    char rx_line_buffer[HEADLESS_MAX_LINE_LENGTH + 1] = {0};
    int rx_line_buffer_idx = 0;
    bool rx_ignore_current_line = false;

    while (true) {
        TickType_t wait_ticks = (rx_line_buffer_idx > 0 || rx_ignore_current_line)
                                    ? pdMS_TO_TICKS(HEADLESS_RX_PARTIAL_LINE_TIMEOUT_MS)
                                    : portMAX_DELAY;
        uint8_t buf = 0;
        int read_bytes = uart_read_bytes(HEADLESS_UART_CHANNEL, &buf, 1, wait_ticks);
        if (read_bytes < 0) {
            log_e("UART RX read error");
            headless_rx_reset_line(rx_line_buffer, &rx_line_buffer_idx, &rx_ignore_current_line);
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }
        if (read_bytes == 0) {
            if (rx_line_buffer_idx > 0 || rx_ignore_current_line) {
                log_w(
                    "Discarding partial headless line after %d ms of silence",
                    HEADLESS_RX_PARTIAL_LINE_TIMEOUT_MS);
                headless_rx_reset_line(rx_line_buffer, &rx_line_buffer_idx, &rx_ignore_current_line);
            }
            continue;
        }

        if (buf == '\n' || buf == '\r') {
            if (rx_ignore_current_line) {
                log_d("Last instruction was ignored because its size exceeded HEADLESS_MAX_LINE_LENGTH");
            } else {
                headless_process_line(rx_line_buffer);
            }
            headless_rx_reset_line(rx_line_buffer, &rx_line_buffer_idx, &rx_ignore_current_line);
            continue;
        }

        if (rx_ignore_current_line) {
            continue;
        }

        if (rx_line_buffer_idx >= HEADLESS_MAX_LINE_LENGTH) {
            log_e(
                "Current buffer length exceeds HEADLESS_MAX_LINE_LENGTH, ignoring everything until the next line");
            rx_ignore_current_line = true;
            continue;
        }

        rx_line_buffer[rx_line_buffer_idx++] = (char)buf;
        rx_line_buffer[rx_line_buffer_idx] = '\0';
    }
}

void headless_tx_wake() {
    if (headless_tx_task_handle != NULL) {
        xTaskNotifyGive(headless_tx_task_handle);
    }
}

static bool headless_tx_write(int fd, char *message) {
    log_d("Sending headless message: %s", message);
    if (write(fd, message, strnlen(message, HEADLESS_MAX_LINE_LENGTH + 1)) == -1) {
        log_e("Could not write buffer to headless serial: %d", errno);
        free(message);
        return false;
    }

    free(message);
    return true;
}

static char *headless_serialize_message(HeadlessMessageType type, const JsonDocument &payload);

// Write a pending Grbl ACK before ordinary traffic.
// 1 = written, 0 = nothing sent, -1 = UART write failed and the ACK stays pending.
static int headless_tx_write_grbl_ack(int fd) {
    int id = 0;
    bool success = false;
    if (!headless_copy_pending_grbl_ack(&id, &success)) {
        return 0;
    }

    StaticJsonDocument<128> ack_payload;
    ack_payload["id"] = id;
    ack_payload["success"] = success;
    char *message = headless_serialize_message(HEADLESS_MESSAGE_TYPE_GRBL_ACK, ack_payload);
    if (message == NULL) {
        return 0;
    }

    if (!headless_tx_write(fd, message)) {
        return -1;
    }

    headless_commit_pending_grbl_ack();
    return 1;
}

static void headless_tx_task(void *param) {
    while (true) {
        int fd;
        if ((fd = open(HEADLESS_UART_FILE, O_WRONLY)) == -1) {
            log_e("Could not open headless UART in write-only mode, trying again in 2s (errno=%d)", errno);
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }

        while (true) {
            int ack_status = headless_tx_write_grbl_ack(fd);
            if (ack_status < 0) {
                break;
            }
            if (ack_status > 0) {
                continue;
            }
            if (headless_grbl_ack_is_pending()) {
                // The ACK line could not be allocated. Retry it before queued traffic.
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
                continue;
            }

            char *message = NULL;
            if (xQueueReceive(headless_tx_msg_queue, &message, 0) == pdTRUE) {
                if (!headless_tx_write(fd, message)) {
                    break;
                }
                continue;
            }

            // Producers notify after queueing a message.
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        }

        close(fd);
    }
}

static char *headless_serialize_doc(const JsonDocument &doc) {
    if (doc.overflowed()) {
        log_e("Refusing to send an incomplete JSON payload");
        return NULL;
    }

    const size_t json_length = measureJson(doc);
    if (json_length > HEADLESS_MAX_LINE_LENGTH) {
        log_e("Headless JSON message is too long (%u bytes)", json_length);
        return NULL;
    }

    char *message = (char *)malloc(json_length + 2);
    if (message == NULL) {
        log_e("Headless: malloc failed for TX message");
        return NULL;
    }

    serializeJson(doc, message, json_length + 1);
    message[json_length] = '\n';
    message[json_length + 1] = '\0';
    return message;
}

static bool headless_enqueue_doc(const JsonDocument &doc) {
    char *message = headless_serialize_doc(doc);
    if (message == NULL) {
        return false;
    }

    log_d("Scheduling headless message: %s", message);
    if (xQueueSendToBack(headless_tx_msg_queue, &message, 0) != pdTRUE) {
        log_w("Headless TX queue seems to be full, a message was dropped");
        free(message);
        return false;
    }

    headless_tx_wake();
    return true;
}

static char *headless_serialize_message(HeadlessMessageType type, const JsonDocument &payload) {
    if (payload.overflowed()) {
        log_e("Refusing to send an incomplete JSON payload");
        return NULL;
    }

    DynamicJsonDocument doc(payload.memoryUsage() + 256);
    if (doc.capacity() == 0) {
        log_e("Failed to allocate headless JSON document");
        return NULL;
    }

    doc["t"] = type;
    doc["p"] = payload;
    if (doc.overflowed()) {
        log_e("Headless JSON document is too small");
        return NULL;
    }
    return headless_serialize_doc(doc);
}

bool headless_send_message(HeadlessMessageType type, const JsonDocument &payload) {
    if (payload.overflowed()) {
        log_e("Refusing to send an incomplete JSON payload");
        return false;
    }

    DynamicJsonDocument doc(payload.memoryUsage() + 256);
    if (doc.capacity() == 0) {
        log_e("Failed to allocate headless JSON document");
        return false;
    }

    doc["t"] = type;
    doc["p"] = payload;
    return headless_enqueue_doc(doc);
}

void headless_send_status_update() {
    StaticJsonDocument<1024> doc;
    doc["t"] = HEADLESS_MESSAGE_TYPE_STATUS;
    JsonObject payload = doc.createNestedObject("p");

    MachineStatus status;
    machine_status_read(&status);
    machine_status_write_headless(payload, status);

    headless_enqueue_doc(doc);
}

bool headless_send_grbl_report() {
    StaticJsonDocument<1024> doc;
    doc["t"] = HEADLESS_MESSAGE_TYPE_GRBL_REPORT;
    JsonObject payload = doc.createNestedObject("p");

    GrblReport report;
    grbl_report_read(&report);
    grbl_report_write_headless(payload, report);

    return headless_enqueue_doc(doc);
}

static void headless_status_update_task(void *param) {
    while (true) {
        uint8_t pending_updates = xEventGroupGetBits(headless_update_event_group);
        bool pending_grbl_report_update = (pending_updates & HEADLESS_UPDATE_GRBL_REPORT) != 0;
        bool pending_status_update = (pending_updates & HEADLESS_UPDATE_STATUS) != 0;

        static unsigned long last_forced_update_time = 0;
        unsigned long current_time = millis();
        if (last_forced_update_time == 0) {
            last_forced_update_time = current_time;
        }

        unsigned long delta_time = current_time - last_forced_update_time;
        bool force_update = false;
        if (delta_time > HEADLESS_FORCED_UPDATE_INTERVAL_MS) {
            force_update = true;
            last_forced_update_time = current_time;
        }

        if (force_update || pending_grbl_report_update) {
            headless_send_grbl_report();
            xEventGroupClearBits(headless_update_event_group, HEADLESS_UPDATE_GRBL_REPORT);
        }

        if (force_update || pending_status_update) {
            headless_send_status_update();
            xEventGroupClearBits(headless_update_event_group, HEADLESS_UPDATE_STATUS);
        }

        // Check every HEADLESS_UPDATE_CHECK_INTERVAL_MS milliseconds if there are any pending updates
        vTaskDelay(pdMS_TO_TICKS(HEADLESS_UPDATE_CHECK_INTERVAL_MS));
    }
}

void headless_serial_init() {
    headless_parser_init();

    // Set-up UART channel/pins
    const uart_config_t uart_config = {
        .baud_rate = HEADLESS_UART_BAUD_RATE,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .source_clk = UART_SCLK_APB,
    };

    ESP_ERROR_CHECK(uart_param_config(HEADLESS_UART_CHANNEL, &uart_config));
    ESP_ERROR_CHECK(uart_set_pin(HEADLESS_UART_CHANNEL, PIN_HEADLESS_TX, PIN_HEADLESS_RX, -1, -1));
    ESP_ERROR_CHECK(uart_driver_install(
        HEADLESS_UART_CHANNEL,
        HEADLESS_UART_RX_BUFFER_SIZE,
        HEADLESS_UART_TX_BUFFER_SIZE,
        0,
        NULL,
        0));

    // Set-up VFS to use UART driver
    esp_vfs_dev_uart_use_driver(HEADLESS_UART_CHANNEL);

    // Start TX/RX consumers
    xTaskCreatePinnedToCore(
        headless_rx_task,
        "headless_rx",
        TASK_HEADLESS_RX_STACK_SIZE,
        NULL,
        TASK_HEADLESS_RX_PRIORITY,
        &headless_rx_task_handle,
        TASK_HEADLESS_RX_CORE_ID);

    xTaskCreatePinnedToCore(
        headless_tx_task,
        "headless_tx",
        TASK_HEADLESS_TX_STACK_SIZE,
        NULL,
        TASK_HEADLESS_TX_PRIORITY,
        &headless_tx_task_handle,
        TASK_HEADLESS_TX_CORE_ID);

    xTaskCreatePinnedToCore(
        headless_status_update_task,
        "headless_status_update",
        TASK_HEADLESS_STATUS_UPDATE_STACK_SIZE,
        NULL,
        TASK_HEADLESS_STATUS_UPDATE_PRIORITY,
        &headless_status_update_task_handle,
        TASK_HEADLESS_STATUS_UPDATE_CORE_ID);
}

void headless_notify_update(uint8_t update_types) { xEventGroupSetBits(headless_update_event_group, update_types); }

bool headless_send_grbl_message(const char *message) {
    StaticJsonDocument<128> payload;
    payload["message"] = message;

    return headless_send_message(HEADLESS_MESSAGE_TYPE_GRBL_MESSAGE, payload);
}
