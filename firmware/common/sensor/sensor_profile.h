// Declarative per-sensor-type profile table: single source of truth replacing scattered type == ... checks.
// Hardware presence remains compile-time gated by BOARD_HAS_*; protocol and policy defaults live here so
// runtime type overrides (LaunchPad / DIY sensors via OWS_CFG_TYPE) keep working without per-board builds.
#pragma once

#include <stdint.h>

typedef enum {
    SENSOR_KIND_CONTACT = 0,  // binary edge (A2): contact v1 / v2
    SENSOR_KIND_MOTION = 1,   // PIR pulse state machine (sensor_pir.c): motion v1 / v2
    SENSOR_KIND_LEAK = 2,     // leak + optional probe (EA): leak v2
    SENSOR_KIND_CLIMATE = 3,  // SHTC3 delta sampling (E8): climate v2
} sensor_kind_t;

enum {
    SENSOR_PROF_V1_TIMING = 1u << 0,    // 4 h default heartbeat, info period 6 (vs v2: 2 h, period 12)
    SENSOR_PROF_JOIN_REPORT = 1u << 1,  // send state report before A1 on join (v2 contact/motion)
    SENSOR_PROF_TX_BLANK = 1u << 2,     // blank INPUT_EVENT IRQ for 2 s after RF TX (PIR self-trigger guard)
    SENSOR_PROF_RESET_CTR = 1u << 3,    // reset event counter to 0 at join (captured on contact v2 / motion v1)
};

typedef struct {
    uint8_t type;           // SENSOR_CONTACT_V1 .. SENSOR_MOTION_V2
    uint8_t kind;           // sensor_kind_t
    uint8_t flags;          // SENSOR_PROF_*
    uint8_t fw_version;     // stock A3 fw_version byte
    uint8_t a3_extra[3];    // stock A3[10..12]
    uint8_t sl_cooldown_m;  // offline SL_HELLO expedite cooldown in minutes (0 = never expedite)
} sensor_profile_t;

// Returns the profile for `type`, or NULL if `type` is not a supported sensor type.
const sensor_profile_t *sensor_profile_find(uint8_t type);

// Returns the profile for `type`, falling back to SENSOR_CONTACT_V1 if unknown.
const sensor_profile_t *sensor_profile(uint8_t type);
