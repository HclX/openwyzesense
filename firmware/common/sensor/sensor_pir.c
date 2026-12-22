// Wyze motion sensor retriggerable clear timer (0xA2) and optional stock 12 x 10 s PIR pulse summary (0xAB).
#include "sensor_internal.h"

#include <string.h>

#include "timeutil.h"

#ifndef OWS_MOTION_SUMMARY
#define OWS_MOTION_SUMMARY 0
#endif

#if OWS_MOTION_SUMMARY
#define PIR_BUCKET_MS  10000u   // stock motion_v1: twelve 10 s PIR pulse buckets
#define PIR_SUMMARY_MS 120000u  // stock motion_v1 v0.0.0.25: 0xAB summary every 120 s while active
#endif
#define PIR_CLEAR_MS 300000u  // default 5 min clear after last PIR pulse (stock gateway B0[9] overrides)

static uint32_t pir_clear_ms(const sensor_t *s)
{
    return s->pir.clear_ms ? s->pir.clear_ms : PIR_CLEAR_MS;
}

#if OWS_MOTION_SUMMARY
static void pir_rotate_buckets(sensor_t *s, uint32_t now)
{
    while (time_reached(now, s->pir.bucket_at)) {
        s->pir.buckets[s->pir.idx] = s->pir.pulses;
        s->pir.pulses = 0;
        s->pir.idx = (uint8_t)((s->pir.idx + 1u) % 12u);
        s->pir.bucket_at += PIR_BUCKET_MS;
    }
}
#endif

void sensor_pir_tick(sensor_t *s, uint32_t now)
{
    if (!s->pir.active || s->state != SENSOR_JOINED) {
        return;
    }
#if OWS_MOTION_SUMMARY
    pir_rotate_buckets(s, now);
    if (time_reached(now, s->pir.summary_at)) {
        memcpy(s->pir.summary, s->pir.buckets, 12);
        memset(s->pir.buckets, 0, sizeof s->pir.buckets);
        s->pir.summary_at += PIR_SUMMARY_MS;
        sensor_queue_report(s, APP_MOTION_SUMMARY, now);
    }
#endif
    if (time_reached(now, s->pir.clear_at)) {
        if (s->pir.pin_high) {
            s->pir.clear_at = now + pir_clear_ms(s);
        } else {
            s->pir.active = false;
            s->state_byte = 0;
            sensor_queue_report(s, APP_EVENT, now);
        }
    }
}

void sensor_pir_next_event(const sensor_t *s, uint32_t now, uint32_t *wait)
{
    if (s->state != SENSOR_JOINED || !s->pir.active) {
        return;
    }
#if OWS_MOTION_SUMMARY
    time_min_wait(wait, now, s->pir.bucket_at);
    time_min_wait(wait, now, s->pir.summary_at);
#endif
    time_min_wait(wait, now, s->pir.clear_at);
}

void sensor_pir(sensor_t *s, bool active, uint32_t now)
{
    s->pir.pin_high = active;
    if (s->state != SENSOR_JOINED || !active) {
        return;
    }
    if (!s->pir.active) {
        s->pir.active = true;
#if OWS_MOTION_SUMMARY
        s->pir.idx = 0;
        s->pir.pulses = 1;
        memset(s->pir.buckets, 0, sizeof s->pir.buckets);
        s->pir.bucket_at = now + PIR_BUCKET_MS;
        s->pir.summary_at = now + PIR_SUMMARY_MS;
#endif
        s->pir.clear_at = now + pir_clear_ms(s);
        s->state_byte = 1;
        sensor_queue_report(s, APP_EVENT, now);
        return;
    }
#if OWS_MOTION_SUMMARY
    pir_rotate_buckets(s, now);
    if (s->pir.pulses < 255u) {
        s->pir.pulses++;
    }
#endif
    s->pir.clear_at = now + pir_clear_ms(s);
}
