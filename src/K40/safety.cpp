#include "K40/alerts.h"
#include "K40/safety.h"

SafetyDecision safety_decide(uint8_t alerts, GrblState state, RelaysSettings settings) {
    SafetyDecision decision = {
        .force_interlock_off = false,
        .alarm_enabled = false,
    };

    if (((settings.interlock_behavior & INTERLOCK_DISABLE_WHEN_COOLING_ISSUE) != 0) &&
        ((alerts & ALERT_TYPE_COOLING) != 0)) {
        decision.force_interlock_off = true;
    }

    if (((settings.interlock_behavior & INTERLOCK_DISABLE_WHEN_LID_OPENED) != 0) && ((alerts & ALERT_TYPE_LIDS) != 0)) {
        decision.force_interlock_off = true;
    }

    if (((settings.interlock_behavior & INTERLOCK_DISABLE_WHEN_FLAME_SENSOR_TRIGGERED) != 0) &&
        ((alerts & ALERT_TYPE_FLAME_SENSOR) != 0)) {
        decision.force_interlock_off = true;
    }

    if (((settings.alarm_behavior & ALARM_ENABLE_WHEN_COOLING_ISSUE) != 0) && ((alerts & ALERT_TYPE_COOLING) != 0)) {
        decision.alarm_enabled = true;
    }

    if (((settings.alarm_behavior & ALARM_ENABLE_WHEN_FLAME_SENSOR_TRIGGERED) != 0) &&
        ((alerts & ALERT_TYPE_FLAME_SENSOR) != 0)) {
        decision.alarm_enabled = true;
    }

    if (((settings.alarm_behavior & ALARM_ENABLE_WHEN_LID_OPENED) != 0) && ((alerts & ALERT_TYPE_LIDS) != 0)) {
        decision.alarm_enabled = true;
    }

    if (((settings.alarm_behavior & ALARM_ENABLE_WHEN_RUNNING) != 0) && state == GRBL_STATE_RUN) {
        decision.alarm_enabled = true;
    }

    if (((settings.alarm_behavior & ALARM_ENABLE_WHEN_NOT_IDLING) != 0) && state != GRBL_STATE_IDLE) {
        decision.alarm_enabled = true;
    }

    return decision;
}
