#ifndef K40_RELAYS_H
#define K40_RELAYS_H

typedef enum {
    RELAY_ID_INTERLOCK,
    RELAY_ID_ALARM,
    RELAY_ID_LIGHTS,
    RELAY_ID_ACCESSORY,
} RelayId;

typedef enum {
    RELAY_STATE_ENABLED,
    RELAY_STATE_DISABLED
} RelayState;

typedef struct {
    RelayId id;
    RelayState state;
} RelaysCommand;

void relays_init();
bool relays_is_active(RelayId id);
bool relays_is_disabled(RelayId id);
void relays_update();

#endif
