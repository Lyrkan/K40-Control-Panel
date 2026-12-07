#include <Arduino.h>

#include "Grbl/grbl_report.h"
#include "Grbl/grbl_state.h"
#include "K40/alerts.h"
#include "K40/relays.h"
#include "K40/safety.h"
#include "macros.h"
#include "mutex.h"
#include "queues.h"
#include "settings.h"

static const uint8_t relay_gpio[] = {
    12, // RELAY_ID_INTERLOCK
    4,  // RELAY_ID_ALARM
    13, // RELAY_ID_LIGHTS
    26, // RELAY_ID_ACCESSORY
};

static const RelayId relay_ids[] = {RELAY_ID_INTERLOCK, RELAY_ID_ALARM, RELAY_ID_LIGHTS, RELAY_ID_ACCESSORY};

static uint8_t relays_pin(RelayId id) { return relay_gpio[id]; }

static inline uint8_t relays_get_pin_state_value(RelayId id, RelayState state) {
    switch (id) {
    // Relay
    case RELAY_ID_INTERLOCK:
        return (state == RELAY_STATE_ENABLED) ? LOW : HIGH;

    // MOSFETs
    case RELAY_ID_LIGHTS:
    case RELAY_ID_ACCESSORY:
    case RELAY_ID_ALARM:
        return (state == RELAY_STATE_ENABLED) ? HIGH : LOW;
    }

    return LOW;
}

void relays_init() {
    for (int i = 0; i < ARRAY_SIZE(relay_ids); i++) {
        RelayId id = relay_ids[i];
        pinMode(relays_pin(id), OUTPUT);
        digitalWrite(relays_pin(id), relays_get_pin_state_value(id, RELAY_STATE_ENABLED));
    }
}

bool relays_is_active(RelayId id) {
    return digitalRead(relays_pin(id)) == relays_get_pin_state_value(id, RELAY_STATE_ENABLED);
}

bool relays_is_disabled(RelayId id) {
    // Only the interlock can currently be in disabled state
    if (id != RELAY_ID_INTERLOCK) {
        return false;
    }

    TAKE_MUTEX(relays_settings_mutex)
    RelaysSettings settings = relays_settings;
    RELEASE_MUTEX(relays_settings_mutex)

    uint8_t alerts_status = alerts_get_current_alerts();
    return safety_decide(alerts_status, GRBL_STATE_IDLE, settings).force_interlock_off;
}

void relays_update() {
    // Holds the indexes of force disabled relays as a bit mask
    // Those relays should be re-activated automatically when they are not disabled anymore.
    static int8_t force_disabled_indexes = 0;

    TAKE_MUTEX(relays_settings_mutex)
    RelaysSettings settings = relays_settings;
    RELEASE_MUTEX(relays_settings_mutex)

    uint8_t alerts_status = alerts_get_current_alerts();

    TAKE_MUTEX(grbl_last_report_mutex)
    GrblState grbl_state = grbl_last_report.state;
    RELEASE_MUTEX(grbl_last_report_mutex)

    SafetyDecision decision = safety_decide(alerts_status, grbl_state, settings);
    RelayState alarm_state = decision.alarm_enabled ? RELAY_STATE_ENABLED : RELAY_STATE_DISABLED;
    digitalWrite(relays_pin(RELAY_ID_ALARM), relays_get_pin_state_value(RELAY_ID_ALARM, alarm_state));

    // Process new command if there is one
    static RelaysCommand relays_command;

    while (xQueueReceive(relays_command_queue, &relays_command, 0) == pdTRUE) {
        // Make sure we don't activate a relay that is supposed to be disabled
        if (relays_command.state == RELAY_STATE_ENABLED && relays_is_disabled(relays_command.id)) {
            continue;
        }

        digitalWrite(
            relays_pin(relays_command.id),
            relays_get_pin_state_value(relays_command.id, relays_command.state));
    }

    // Make sure disabled relays are not active
    for (int i = 0; i < ARRAY_SIZE(relay_ids); i++) {
        if (relays_is_active(relay_ids[i]) && relays_is_disabled(relay_ids[i])) {
            digitalWrite(relays_pin(relay_ids[i]), relays_get_pin_state_value(relay_ids[i], RELAY_STATE_DISABLED));
            force_disabled_indexes |= 1 << i;
        }

        // Re-activate relays that were previously force disabled if they are not in a disabled state
        if (!relays_is_disabled(relay_ids[i]) && (force_disabled_indexes & (1 << i)) != 0) {
            digitalWrite(relays_pin(relay_ids[i]), relays_get_pin_state_value(relay_ids[i], RELAY_STATE_ENABLED));
            force_disabled_indexes &= ~(1 << i);
        }
    }
}
