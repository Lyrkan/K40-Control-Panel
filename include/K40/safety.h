#ifndef K40_SAFETY_H
#define K40_SAFETY_H

#include <stdint.h>

#include "Grbl/grbl_state.h"
#include "settings.h"

typedef struct {
    bool force_interlock_off;
    bool alarm_enabled;
} SafetyDecision;

SafetyDecision safety_decide(uint8_t alerts, GrblState state, RelaysSettings settings);

#endif
