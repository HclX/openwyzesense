// Declarative per-sensor-type profiles (single source of truth for protocol & policy defaults).
#include "sensor_profile.h"

#include <stddef.h>

#include "wyze_app.h"

// Keep entries aligned with wyze_app.h sensor_type_t.
// sl_cooldown_m: safety-critical leak/contact may expedite an offline SL_HELLO backoff after 1 min (60 s);
// motion/climate stay at 0 so sustained room activity or ambient drift during outages never breaks backoff.
static const sensor_profile_t PROFILES[] = {
    {SENSOR_CONTACT_V1, SENSOR_KIND_CONTACT, SENSOR_PROF_V1_TIMING, 0x10, {0x00, 0x00, 0x00}, 1},
    {SENSOR_MOTION_V1,
     SENSOR_KIND_MOTION,
     SENSOR_PROF_V1_TIMING | SENSOR_PROF_TX_BLANK | SENSOR_PROF_RESET_CTR,
     0x19,
     {0x00, 0x00, 0x00},
     0},
    {SENSOR_LEAK_V2, SENSOR_KIND_LEAK, 0, 0x06, {0x00, 0x00, 0x00}, 1},
    {SENSOR_CLIMATE_V2, SENSOR_KIND_CLIMATE, 0, 0x0F, {0x66, 0x00, 0x00}, 0},
    {SENSOR_CONTACT_V2,
     SENSOR_KIND_CONTACT,
     SENSOR_PROF_JOIN_REPORT | SENSOR_PROF_RESET_CTR,
     0x21,
     {0x2c, 0x01, 0x00},
     1},
    {SENSOR_MOTION_V2, SENSOR_KIND_MOTION, SENSOR_PROF_JOIN_REPORT | SENSOR_PROF_TX_BLANK, 0x12, {0x00, 0x00, 0x00}, 0},
};

const sensor_profile_t *sensor_profile_find(uint8_t type)
{
    for (size_t i = 0; i < sizeof PROFILES / sizeof PROFILES[0]; i++) {
        if (PROFILES[i].type == type) {
            return &PROFILES[i];
        }
    }
    return NULL;
}

const sensor_profile_t *sensor_profile(uint8_t type)
{
    const sensor_profile_t *p = sensor_profile_find(type);
    return p ? p : &PROFILES[0];
}
