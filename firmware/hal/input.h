// The board's inputs: the sensor's switch (a contact sensor's reed switch, a motion sensor's PIR) and its
// button. Levels are logical (true: open / motion / pressed), whatever the pins' polarity. A change wakes
// clock_wait(), also from standby; the app debounces.
#pragma once

#include <stdbool.h>

enum { INPUT_EVENT, INPUT_BUTTON, INPUT_PROBE_EVENT, INPUT_PROBE_PRESENT, INPUT_COUNT };

#define INPUT_PULL_DEFAULT (-1)

// Whether the board has the input.
bool input_present(int input);

bool input_level(int input);

// Overrides INPUT_EVENT polarity (invert flips the board's default active level) and internal resistor pull
// (BOARD_PULL_UP / BOARD_PULL_NONE / BOARD_PULL_DOWN, or INPUT_PULL_DEFAULT for the board's default).
void input_configure_event(bool invert, int pull);

// Enables or disables the event input's hardware power/enable pin (e.g. PIR front-end power on wyze_motion_v1);
// no-op on boards without one.
void input_set_event_power(bool on);

// Enables or disables hardware pin interrupts on the event inputs (INPUT_EVENT, its alt pin, INPUT_PROBE_PRESENT,
// and INPUT_PROBE_EVENT if enabled), e.g. to blank RF TX coupling into a PIR comparator or while pulsing DIO7;
// no-op if INPUT_EVENT is not present.
void input_set_event_irq(bool enable);

// Enables or disables the external probe input buffer and IRQ (INPUT_PROBE_EVENT), so an unplugged floating probe
// line does not draw CMOS shoot-through current or fire spurious wakeups; no-op if INPUT_PROBE_EVENT is not present.
void input_set_probe_enabled(bool enable);
