#include <ArduinoJson.h>

#include "Grbl/grbl_report.h"
#include "Grbl/grbl_serial.h"
#include "Grbl/grbl_state.h"
#include "K40/alerts.h"
#include "K40/cooling.h"
#include "K40/flame_sensor.h"
#include "K40/lids.h"
#include "K40/relays.h"
#include "macros.h"
#include "machine_status.h"
#include "mutex.h"

void machine_status_read(MachineStatus *status) {
    TAKE_MUTEX(cooling_current_status_mutex)
    status->cooling = cooling_values;
    RELEASE_MUTEX(cooling_current_status_mutex)

    TAKE_MUTEX(lids_current_status_mutex)
    status->lids = lids_states;
    RELEASE_MUTEX(lids_current_status_mutex)

    TAKE_MUTEX(flame_sensor_current_status_mutex)
    status->flame_sensor_triggered = flame_sensor_triggered;
    RELEASE_MUTEX(flame_sensor_current_status_mutex)

    status->alerts = alerts_get_current_alerts();

    TAKE_MUTEX(grbl_last_report_mutex)
    status->air_assist_enabled = (grbl_last_report.enabled_accessories & GRBL_ACCESSORY_FLAG_MIST_COOLANT) != 0;
    RELEASE_MUTEX(grbl_last_report_mutex)

    status->interlock_active = relays_is_active(RELAY_ID_INTERLOCK);
    status->alarm_active = relays_is_active(RELAY_ID_ALARM);
    status->lights_active = relays_is_active(RELAY_ID_LIGHTS);
    status->accessory_active = relays_is_active(RELAY_ID_ACCESSORY);
    status->uart = grbl_get_serial_status();
}

void machine_status_write_headless(JsonVariant payload, const MachineStatus &status) {
    payload["sensors"]["cooling"]["flow"]["in"] = status.cooling.input_flow;
    payload["sensors"]["cooling"]["flow"]["out"] = status.cooling.output_flow;
    payload["sensors"]["cooling"]["temp"]["in"] = status.cooling.input_temperature;
    payload["sensors"]["cooling"]["temp"]["out"] = status.cooling.output_temperature;

    payload["sensors"]["lids"]["front"] = status.lids.front_opened ? "opened" : "closed";
    payload["sensors"]["lids"]["back"] = status.lids.back_opened ? "opened" : "closed";
    payload["sensors"]["flame_sensor"] = status.flame_sensor_triggered ? "triggered" : "ok";

    payload["alerts"]["cooling"] = (status.alerts & ALERT_TYPE_COOLING) != 0;
    payload["alerts"]["lids"] = (status.alerts & ALERT_TYPE_LIDS) != 0;
    payload["alerts"]["flame_sensor"] = (status.alerts & ALERT_TYPE_FLAME_SENSOR) != 0;

    payload["relays"]["interlock"] = status.interlock_active;
    payload["relays"]["alarm"] = status.alarm_active;
    payload["relays"]["lights"] = status.lights_active;
    payload["relays"]["accessory"] = status.accessory_active;
    payload["relays"]["air_assist"] = status.air_assist_enabled;

    payload["uart"] = status.uart;
}

void machine_status_write_http_sensors(JsonVariant state, const MachineStatus &status) {
    state["sensors"]["cooling"]["flow"]["input"] = status.cooling.input_flow;
    state["sensors"]["cooling"]["flow"]["output"] = status.cooling.output_flow;
    state["sensors"]["cooling"]["temp"]["input"] = status.cooling.input_temperature;
    state["sensors"]["cooling"]["temp"]["output"] = status.cooling.output_temperature;

    state["sensors"]["lids"]["front"] = status.lids.front_opened ? "opened" : "closed";
    state["sensors"]["lids"]["back"] = status.lids.back_opened ? "opened" : "closed";
    state["sensors"]["flame_sensor"]["triggered"] = status.flame_sensor_triggered;
}

void machine_status_write_http_alerts(JsonVariant state, const MachineStatus &status) {
    state["alerts"]["cooling"] = (status.alerts & ALERT_TYPE_COOLING) != 0;
    state["alerts"]["lids"] = (status.alerts & ALERT_TYPE_LIDS) != 0;
    state["alerts"]["flame_sensor"] = (status.alerts & ALERT_TYPE_FLAME_SENSOR) != 0;
}

void machine_status_write_http_relays(JsonVariant state, const MachineStatus &status) {
    state["relays"]["interlock"] = status.interlock_active;
    state["relays"]["alarm"] = status.alarm_active;
    state["relays"]["lights"] = status.lights_active;
    state["relays"]["accessory"] = status.accessory_active;
}

void grbl_report_read(GrblReport *report) {
    TAKE_MUTEX(grbl_last_report_mutex)
    *report = grbl_last_report;
    RELEASE_MUTEX(grbl_last_report_mutex)
}

static void grbl_report_write_common(JsonVariant target, const GrblReport &report) {
    if (report.w_pos.is_set) {
        target["w_pos"]["x"] = report.w_pos.x;
        target["w_pos"]["y"] = report.w_pos.y;
        target["w_pos"]["z"] = report.w_pos.z;
    } else {
        target["w_pos"] = nullptr;
    }

    if (report.m_pos.is_set) {
        target["m_pos"]["x"] = report.m_pos.x;
        target["m_pos"]["y"] = report.m_pos.y;
        target["m_pos"]["z"] = report.m_pos.z;
    } else {
        target["m_pos"] = nullptr;
    }

    if (report.wco.is_set) {
        target["wco"]["x"] = report.wco.x;
        target["wco"]["y"] = report.wco.y;
        target["wco"]["z"] = report.wco.z;
    } else {
        target["wco"] = nullptr;
    }

    if (report.buffer_state.is_set) {
        target["buffer"]["planned_buffer_available_blocks"] = report.buffer_state.planned_buffer_available_blocks;
        target["buffer"]["rx_buffer_available_bytes"] = report.buffer_state.rx_buffer_available_bytes;
    } else {
        target["buffer"] = nullptr;
    }

    if (report.feed_state.is_set) {
        target["feed"]["rate"] = report.feed_state.rate;
        target["feed"]["spindle_speed"] = report.feed_state.spindle_speed;
    } else {
        target["feed"] = nullptr;
    }

    target["line_number"] = report.line_number;

    target["active_pins"]["x"] = (report.active_pins & GRBL_PIN_FLAG_X) != 0;
    target["active_pins"]["y"] = (report.active_pins & GRBL_PIN_FLAG_Y) != 0;
    target["active_pins"]["z"] = (report.active_pins & GRBL_PIN_FLAG_Z) != 0;
    target["active_pins"]["p"] = (report.active_pins & GRBL_PIN_FLAG_P) != 0;
    target["active_pins"]["d"] = (report.active_pins & GRBL_PIN_FLAG_D) != 0;
    target["active_pins"]["h"] = (report.active_pins & GRBL_PIN_FLAG_H) != 0;
    target["active_pins"]["r"] = (report.active_pins & GRBL_PIN_FLAG_R) != 0;
    target["active_pins"]["s"] = (report.active_pins & GRBL_PIN_FLAG_S) != 0;
}

void grbl_report_write_headless(JsonVariant payload, const GrblReport &report) {
    payload["state"] = report.state;
    payload["alarm"] = report.alarm;
    grbl_report_write_common(payload, report);
    payload["active_accessories"]["spindle_cw"] = (report.enabled_accessories & GRBL_ACCESSORY_FLAG_SPINDLE_CW) != 0;
    payload["active_accessories"]["spindle_ccw"] = (report.enabled_accessories & GRBL_ACCESSORY_FLAG_SPINDLE_CCW) != 0;
    payload["active_accessories"]["flood_coolant"] =
        (report.enabled_accessories & GRBL_ACCESSORY_FLAG_FLOOD_COOLANT) != 0;
    payload["active_accessories"]["mist_coolant"] =
        (report.enabled_accessories & GRBL_ACCESSORY_FLAG_MIST_COOLANT) != 0;
}

void grbl_report_write_http(JsonVariant state, const GrblReport &report) {
    state["state"] = report.state;
    grbl_report_write_common(state, report);
}
