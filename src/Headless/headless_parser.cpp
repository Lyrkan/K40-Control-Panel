#include <Arduino.h>
#include <string.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/queue.h>
#include <ArduinoJson.h>

#include "Headless/headless_parser.h"
#include "Headless/headless_serial.h"
#include "K40/relays.h"
#include "Grbl/grbl_serial.h"
#include "queues.h"
#include "settings.h"

// Binary semaphore: taken by the RX task, given by the TX task once the ACK
// has been written. A mutex cannot be given by a task other than its owner.
static SemaphoreHandle_t headless_grbl_command_slot = NULL;
static portMUX_TYPE headless_grbl_ack_mux = portMUX_INITIALIZER_UNLOCKED;

// The in-flight command id. Only one Grbl command is accepted at a time.
static int headless_grbl_message_id = 0;
static int headless_grbl_ack_id = 0;
static bool headless_grbl_ack_success = false;
static bool headless_grbl_ack_pending = false;

void headless_parser_init() {
    if (headless_grbl_command_slot == NULL) {
        headless_grbl_command_slot = xSemaphoreCreateBinary();
        xSemaphoreGive(headless_grbl_command_slot);
    }
}

bool headless_grbl_ack_is_pending() {
    portENTER_CRITICAL(&headless_grbl_ack_mux);
    bool pending = headless_grbl_ack_pending;
    portEXIT_CRITICAL(&headless_grbl_ack_mux);
    return pending;
}

bool headless_copy_pending_grbl_ack(int *id, bool *success) {
    portENTER_CRITICAL(&headless_grbl_ack_mux);
    bool pending = headless_grbl_ack_pending;
    if (pending) {
        *id = headless_grbl_ack_id;
        *success = headless_grbl_ack_success;
    }
    portEXIT_CRITICAL(&headless_grbl_ack_mux);
    return pending;
}

void headless_commit_pending_grbl_ack() {
    portENTER_CRITICAL(&headless_grbl_ack_mux);
    headless_grbl_ack_pending = false;
    portEXIT_CRITICAL(&headless_grbl_ack_mux);
    xSemaphoreGive(headless_grbl_command_slot);
}

// Record the ACK and return. The TX task writes it before other traffic and
// releases the command slot, so a later command waits until the host's ACK
// is actually on the wire. This does not block the caller.
static void headless_finish_grbl_command(bool success) {
    portENTER_CRITICAL(&headless_grbl_ack_mux);
    headless_grbl_ack_id = headless_grbl_message_id;
    headless_grbl_ack_success = success;
    headless_grbl_ack_pending = true;
    portEXIT_CRITICAL(&headless_grbl_ack_mux);
    headless_tx_wake();
}

void headless_process_line(char *line) {
    // Make sure we have at least one char
    if (line[0] == '\0') {
        log_d("Ignoring the current buffer since it was empty (probably caused by a CRLF being sent)");
        return;
    }

    log_d("Received Headless data: %s", line);

    // Parse JSON input
    DynamicJsonDocument doc(HEADLESS_RX_JSON_CAPACITY);
    if (doc.capacity() == 0) {
        log_e("Failed to allocate JSON document");
        return;
    }
    DeserializationError error = deserializeJson(doc, line);
    if (error) {
        log_e("Failed to parse JSON input: %s", error.c_str());
        return;
    }

    // Validate required fields
    if (!doc.containsKey("a")) {
        log_e("Missing required field 'a' (action)");
        return;
    }

    HeadlessActionType action = static_cast<HeadlessActionType>(doc["a"].as<int>());
    JsonVariant payload = doc["p"];

    switch (action) {
    case HEADLESS_ACTION_TYPE_GRBL: {
        if (!payload.containsKey("message") || !payload.containsKey("id")) {
            log_e("GRBL action requires 'message' and 'id' fields in payload");
            return;
        }

        const char *message = payload["message"].as<const char *>();
        if (message == nullptr) {
            log_e("GRBL action 'message' must be a string");
            StaticJsonDocument<128> ack_payload;
            ack_payload["id"] = payload["id"];
            ack_payload["success"] = false;
            headless_send_message(HEADLESS_MESSAGE_TYPE_GRBL_ACK, ack_payload);
            break;
        }

        if (xSemaphoreTake(headless_grbl_command_slot, pdMS_TO_TICKS(100)) != pdTRUE) {
            log_w("Previous headless GRBL command still pending, sending failure ACK");
            StaticJsonDocument<128> ack_payload;
            ack_payload["id"] = payload["id"];
            ack_payload["success"] = false;
            headless_send_message(HEADLESS_MESSAGE_TYPE_GRBL_ACK, ack_payload);
            break;
        }

        headless_grbl_message_id = payload["id"];

        GrblCommandCallbacks callbacks;
        callbacks.on_success = []() -> void { headless_finish_grbl_command(true); };
        callbacks.on_failure = []() -> void { headless_finish_grbl_command(false); };

        if (!grbl_send_message(message, callbacks)) {
            headless_finish_grbl_command(false);
        }
        break;
    }

    case HEADLESS_ACTION_TYPE_SETTINGS_GET:
    case HEADLESS_ACTION_TYPE_SETTINGS_SET: {
        if (action == HEADLESS_ACTION_TYPE_SETTINGS_SET) {
            if (!payload.is<JsonObject>()) {
                log_e("Settings SET action requires an object payload");
            } else {
                JsonObject settings = payload.as<JsonObject>();
                settings_update_from_json(settings);
            }
        }

        // Send back the updated settings
        DynamicJsonDocument settings_payload(HEADLESS_SETTINGS_JSON_CAPACITY);
        if (settings_payload.capacity() == 0) {
            log_e("Failed to allocate settings JSON document");
            break;
        }
        settings_get_json(settings_payload);
        if (settings_payload.overflowed()) {
            log_e("Settings JSON document is too small");
            break;
        }
        if (!headless_send_message(HEADLESS_MESSAGE_TYPE_SETTINGS, settings_payload)) {
            log_e("Failed to send settings");
        }
        break;
    }

    case HEADLESS_ACTION_TYPE_STATUS:
        headless_notify_update(HEADLESS_UPDATE_STATUS);
        break;

    case HEADLESS_ACTION_TYPE_RELAYS_SET: {
        if (!payload.is<JsonObject>()) {
            log_e("Relays SET action requires an object payload");
            return;
        }

        JsonObject relays = payload.as<JsonObject>();

        // Handle interlock relay
        if (relays.containsKey("interlock")) {
            RelaysCommand command = {
                .pin = RELAY_PIN_INTERLOCK,
                .state = relays["interlock"].as<bool>() ? RELAY_STATE_ENABLED : RELAY_STATE_DISABLED,
            };
            xQueueSendToBack(relays_command_queue, &command, pdMS_TO_TICKS(100));
        }

        // Handle air assist
        if (relays.containsKey("air_assist")) {
            GrblCommandCallbacks callbacks;
            callbacks.on_failure = []() -> void { log_e("Air assist toggle failed or timed out"); };
            grbl_toggle_air_assist(relays["air_assist"].as<bool>(), callbacks);
        }

        // Handle lights
        if (relays.containsKey("lights")) {
            RelaysCommand command = {
                .pin = RELAY_PIN_LIGHTS,
                .state = relays["lights"].as<bool>() ? RELAY_STATE_ENABLED : RELAY_STATE_DISABLED,
            };
            xQueueSendToBack(relays_command_queue, &command, pdMS_TO_TICKS(100));
        }

        // Handle accessory
        if (relays.containsKey("accessory")) {
            RelaysCommand command = {
                .pin = RELAY_PIN_ACCESSORY,
                .state = relays["accessory"].as<bool>() ? RELAY_STATE_ENABLED : RELAY_STATE_DISABLED,
            };
            xQueueSendToBack(relays_command_queue, &command, pdMS_TO_TICKS(100));
        }
        break;
    }

    default:
        log_e("Unknown action type: %d", action);
        break;
    }
}
