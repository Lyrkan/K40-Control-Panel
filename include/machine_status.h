#ifndef MACHINE_STATUS_H
#define MACHINE_STATUS_H

#include <ArduinoJson.h>

#include "Grbl/grbl_report.h"
#include "Grbl/grbl_serial.h"
#include "K40/cooling.h"
#include "K40/lids.h"

typedef struct {
    CoolingValues cooling;
    LidsStates lids;
    bool flame_sensor_triggered;
    uint8_t alerts;
    bool interlock_active;
    bool alarm_active;
    bool lights_active;
    bool accessory_active;
    bool air_assist_enabled;
    GrblSerialStatus uart;
} MachineStatus;

void machine_status_read(MachineStatus *status);
void machine_status_write_headless(JsonVariant payload, const MachineStatus &status);
void machine_status_write_http_sensors(JsonVariant state, const MachineStatus &status);
void machine_status_write_http_alerts(JsonVariant state, const MachineStatus &status);
void machine_status_write_http_relays(JsonVariant state, const MachineStatus &status);

void grbl_report_read(GrblReport *report);
void grbl_report_write_headless(JsonVariant payload, const GrblReport &report);
void grbl_report_write_http(JsonVariant state, const GrblReport &report);

#endif
