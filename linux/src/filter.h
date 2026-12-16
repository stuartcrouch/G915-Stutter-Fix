// SPDX-License-Identifier: MIT
//
// The debounce state machine, ported from KeyboardHookFilter.cs. It is kept
// free of evdev/uinput so the exact behaviour can be unit-tested with plain
// timestamps.

#ifndef G915FIX_FILTER_H
#define G915FIX_FILTER_H

#include <linux/input-event-codes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FILTER_KEY_COUNT KEY_CNT

typedef enum {
    FILTER_MODE_REPRESS = 0, // BlockRepress: drop the spurious re-press
    FILTER_MODE_RELEASE = 1, // BlockRelease: withhold the spurious release
    FILTER_MODE_OFF = 2      // pass everything through (used for game detection)
} filter_mode;

typedef enum {
    FILTER_PASS = 0,  // forward the event unchanged
    FILTER_DROP,      // swallow the event
    FILTER_DEFER_UP   // swallow the release and forward it at delay_ns
} filter_action;

typedef struct {
    filter_action action;
    uint64_t delay_ns;        // FILTER_DEFER_UP: how long to hold the release
    uint64_t gap_ns;          // time since the previous release, 0 if unknown
    bool cancelled_pending;   // discard any stored deferred release for this key
} filter_result;

typedef struct filter filter;

filter *filter_create(filter_mode mode, double threshold_ms);
void filter_destroy(filter *f);
void filter_reset(filter *f);
void filter_set_threshold(filter *f, uint16_t code, double threshold_ms);
void filter_set_excluded(filter *f, uint16_t code, bool excluded);
void filter_set_burst_bypass(filter *f, bool enabled);
void filter_set_pressed(filter *f, uint16_t code, bool pressed);
void filter_set_mode(filter *f, filter_mode mode);

filter_mode filter_mode_of(const filter *f);
double filter_threshold_ms(const filter *f, uint16_t code);
double filter_default_threshold_ms(const filter *f);

// Feed one EV_KEY event (value 1 = press, 0 = release, 2 = autorepeat) with a
// CLOCK_MONOTONIC timestamp in nanoseconds.
filter_result filter_key(filter *f, uint16_t code, int value, uint64_t now_ns);

// Earliest deferred release that is still waiting, if any.
bool filter_next_deadline(const filter *f, uint64_t *deadline_ns);

// Releases whose deadline has passed; returns how many codes were written.
size_t filter_expire(filter *f, uint64_t now_ns, uint16_t *released, size_t max_released);

#endif
