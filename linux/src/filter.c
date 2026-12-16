// SPDX-License-Identifier: MIT
//
// Port of the Windows KeyboardHookFilter state machine. The Windows version
// sees WM_KEYDOWN/WM_KEYUP, the macOS version sees CGEvent keyDown/keyUp;
// Linux evdev gives the same three values (0 release, 1 press, 2 autorepeat)
// so the logic maps over directly.

#include "filter.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

// Burst-bypass tuning, matching the Windows filter: a gap shorter than 25 ms
// between consecutive key-downs of any key counts as machine speed, and two
// such gaps in a row (three keys inside ~50 ms) switch the bypass on. A normal
// keyboard never reaches it; a YubiKey does within its first characters.
#define BURST_GAP_NS (25ULL * 1000ULL * 1000ULL)
#define BURST_MIN_STREAK 2

struct filter {
    filter_mode mode;
    double default_threshold_ms;

    double threshold_ms[FILTER_KEY_COUNT];
    uint64_t threshold_ns[FILTER_KEY_COUNT];
    bool excluded[FILTER_KEY_COUNT];

    // BlockRepress state. A dropped bounce press sets swallow_next_up so its
    // matching release is dropped too and the stream stays balanced.
    bool is_pressed[FILTER_KEY_COUNT];
    uint64_t last_up_ns[FILTER_KEY_COUNT];
    bool swallow_next_up[FILTER_KEY_COUNT];

    // BlockRelease state. A withheld release waits for a bounce press; if one
    // arrives the release is cancelled and the key stays logically held.
    bool pending_up[FILTER_KEY_COUNT];
    uint64_t pending_deadline_ns[FILTER_KEY_COUNT];
    uint64_t pending_since_ns[FILTER_KEY_COUNT];

    bool burst_bypass;
    uint64_t last_down_ns;
    int rapid_streak;
    bool in_burst;
};

static uint64_t ms_to_ns(double ms)
{
    if (ms < 1.0) {
        ms = 1.0;
    }
    return (uint64_t)llround(ms * 1000000.0);
}

static bool burst_active(const filter *f)
{
    return f->burst_bypass && f->in_burst;
}

static void update_burst_state(filter *f, uint64_t now_ns)
{
    if (!f->burst_bypass) {
        return;
    }

    uint64_t gap = now_ns - f->last_down_ns;
    if (f->last_down_ns != 0 && gap < BURST_GAP_NS) {
        if (f->rapid_streak < BURST_MIN_STREAK) {
            f->rapid_streak++;
        }
    } else {
        f->rapid_streak = 0;
    }

    f->last_down_ns = now_ns;
    f->in_burst = f->rapid_streak >= BURST_MIN_STREAK;
}

static void cancel_pending(filter *f, uint16_t code)
{
    f->pending_up[code] = false;
    f->pending_deadline_ns[code] = 0;
    f->pending_since_ns[code] = 0;
}

filter *filter_create(filter_mode mode, double threshold_ms)
{
    filter *f = calloc(1, sizeof(*f));
    if (f == NULL) {
        return NULL;
    }

    f->mode = mode;
    f->default_threshold_ms = threshold_ms > 0.0 ? threshold_ms : 28.0;
    for (size_t i = 0; i < FILTER_KEY_COUNT; i++) {
        f->threshold_ms[i] = f->default_threshold_ms;
        f->threshold_ns[i] = ms_to_ns(f->default_threshold_ms);
    }

    return f;
}

void filter_destroy(filter *f)
{
    free(f);
}

void filter_reset(filter *f)
{
    memset(f->is_pressed, 0, sizeof(f->is_pressed));
    memset(f->last_up_ns, 0, sizeof(f->last_up_ns));
    memset(f->swallow_next_up, 0, sizeof(f->swallow_next_up));
    memset(f->pending_up, 0, sizeof(f->pending_up));
    memset(f->pending_deadline_ns, 0, sizeof(f->pending_deadline_ns));
    memset(f->pending_since_ns, 0, sizeof(f->pending_since_ns));
    f->last_down_ns = 0;
    f->rapid_streak = 0;
    f->in_burst = false;
}

void filter_set_threshold(filter *f, uint16_t code, double threshold_ms)
{
    if (code >= FILTER_KEY_COUNT || threshold_ms < 0.0) {
        return;
    }

    f->threshold_ms[code] = threshold_ms > 0.0 ? threshold_ms : 1.0;
    f->threshold_ns[code] = ms_to_ns(f->threshold_ms[code]);
}

void filter_set_excluded(filter *f, uint16_t code, bool excluded)
{
    if (code < FILTER_KEY_COUNT) {
        f->excluded[code] = excluded;
    }
}

void filter_set_burst_bypass(filter *f, bool enabled)
{
    f->burst_bypass = enabled;
    f->last_down_ns = 0;
    f->rapid_streak = 0;
    f->in_burst = false;
}

void filter_set_pressed(filter *f, uint16_t code, bool pressed)
{
    if (code < FILTER_KEY_COUNT) {
        f->is_pressed[code] = pressed;
    }
}

void filter_set_mode(filter *f, filter_mode mode)
{
    if (f->mode == mode) {
        return;
    }
    f->mode = mode;
    filter_reset(f);
}

filter_mode filter_mode_of(const filter *f)
{
    return f->mode;
}

double filter_threshold_ms(const filter *f, uint16_t code)
{
    if (code >= FILTER_KEY_COUNT) {
        return f->default_threshold_ms;
    }
    return f->threshold_ms[code];
}

double filter_default_threshold_ms(const filter *f)
{
    return f->default_threshold_ms;
}

static filter_result make_result(filter_action action)
{
    filter_result r;
    memset(&r, 0, sizeof(r));
    r.action = action;
    return r;
}

static filter_result handle_repress(filter *f, uint16_t code, int value, uint64_t now_ns)
{
    filter_result r = make_result(FILTER_PASS);

    if (value == 2) {
        // Autorepeat: the key is already held. Only possible after a restart
        // or a SYN_DROPPED resync; remember it and let it through.
        f->is_pressed[code] = true;
        f->swallow_next_up[code] = false;
        return r;
    }

    if (value == 1) {
        uint64_t gap = now_ns - f->last_up_ns[code];
        if (!f->is_pressed[code] && gap < f->threshold_ns[code] && !burst_active(f)) {
            // Bounce press: drop it and its matching release.
            f->swallow_next_up[code] = true;
            r.action = FILTER_DROP;
            r.gap_ns = gap;
            return r;
        }

        f->is_pressed[code] = true;
        f->swallow_next_up[code] = false;
        return r;
    }

    // value == 0, release.
    if (f->swallow_next_up[code]) {
        f->swallow_next_up[code] = false;
        r.action = FILTER_DROP;
        return r;
    }

    f->last_up_ns[code] = now_ns;
    f->is_pressed[code] = false;
    return r;
}

static filter_result handle_release(filter *f, uint16_t code, int value, uint64_t now_ns)
{
    filter_result r = make_result(FILTER_PASS);

    if (value == 2) {
        // A repeat proves the key is still held; a withheld release must not
        // fire. Pass the repeat itself through.
        if (f->pending_up[code]) {
            cancel_pending(f, code);
            r.cancelled_pending = true;
        }
        f->is_pressed[code] = true;
        return r;
    }

    if (burst_active(f)) {
        // Machine-speed burst: defer and swallow nothing.
        if (value == 1) {
            if (f->pending_up[code]) {
                cancel_pending(f, code);
                r.cancelled_pending = true;
            }
            f->is_pressed[code] = true;
        } else if (value == 0) {
            if (f->pending_up[code]) {
                cancel_pending(f, code);
                r.cancelled_pending = true;
            }
            f->is_pressed[code] = false;
            f->last_up_ns[code] = now_ns;
        }
        return r;
    }

    if (value == 1) {
        if (f->pending_up[code]) {
            // A withheld release followed by a press inside the window is a
            // bounce. Cancel the release and swallow the duplicate press so
            // the key stays held.
            uint64_t gap = now_ns - f->pending_since_ns[code];
            cancel_pending(f, code);
            r.action = FILTER_DROP;
            r.cancelled_pending = true;
            r.gap_ns = gap;
            f->swallow_next_up[code] = false;
            return r;
        }

        f->is_pressed[code] = true;
        f->swallow_next_up[code] = false;
        return r;
    }

    // value == 0, release.
    if (f->pending_up[code]) {
        // Already deferring a release for this key; keep withholding.
        r.action = FILTER_DROP;
        return r;
    }

    if (!f->is_pressed[code]) {
        // The matching press was never observed (restart, resync). Let the
        // release pass rather than defer it and inject an unmatched one.
        f->last_up_ns[code] = now_ns;
        return r;
    }

    f->pending_up[code] = true;
    f->pending_deadline_ns[code] = now_ns + f->threshold_ns[code];
    f->pending_since_ns[code] = now_ns;
    r.action = FILTER_DEFER_UP;
    r.delay_ns = f->threshold_ns[code];
    return r;
}

filter_result filter_key(filter *f, uint16_t code, int value, uint64_t now_ns)
{
    filter_result pass = make_result(FILTER_PASS);

    if (code >= FILTER_KEY_COUNT) {
        return pass;
    }

    if (f->mode == FILTER_MODE_OFF) {
        // Pass-through used while a game is running. Keep the state coherent
        // so a later switch back does not see stale presses.
        filter_result r = make_result(FILTER_PASS);
        if (value == 1) {
            f->is_pressed[code] = true;
            f->swallow_next_up[code] = false;
        } else if (value == 0) {
            if (f->pending_up[code]) {
                cancel_pending(f, code);
                r.cancelled_pending = true;
            }
            f->is_pressed[code] = false;
            f->last_up_ns[code] = now_ns;
        } else if (value == 2) {
            f->is_pressed[code] = true;
        }
        return r;
    }

    // Track the input rate for every key, including excluded ones, so the
    // burst decision reflects the real device speed.
    if (value == 1) {
        update_burst_state(f, now_ns);
    }

    if (f->excluded[code]) {
        // Never filter an excluded key, but keep its state coherent. CapsLock
        // is excluded unconditionally by the daemon for the same reason as on
        // Windows: a swallowed or deferred toggle event desyncs its LED.
        if (value == 1) {
            f->is_pressed[code] = true;
            f->swallow_next_up[code] = false;
        } else if (value == 0) {
            f->is_pressed[code] = false;
            f->last_up_ns[code] = now_ns;
        }
        return pass;
    }

    if (f->mode == FILTER_MODE_RELEASE) {
        return handle_release(f, code, value, now_ns);
    }

    return handle_repress(f, code, value, now_ns);
}

bool filter_next_deadline(const filter *f, uint64_t *deadline_ns)
{
    bool found = false;
    uint64_t best = 0;

    for (size_t i = 0; i < FILTER_KEY_COUNT; i++) {
        if (!f->pending_up[i]) {
            continue;
        }
        if (!found || f->pending_deadline_ns[i] < best) {
            best = f->pending_deadline_ns[i];
            found = true;
        }
    }

    if (found && deadline_ns != NULL) {
        *deadline_ns = best;
    }
    return found;
}

size_t filter_expire(filter *f, uint64_t now_ns, uint16_t *released, size_t max_released)
{
    size_t count = 0;

    for (size_t i = 0; i < FILTER_KEY_COUNT; i++) {
        if (!f->pending_up[i] || f->pending_deadline_ns[i] > now_ns) {
            continue;
        }
        // Leave the rest pending when the caller's buffer is full; the next
        // call picks them up rather than losing their releases.
        if (count >= max_released) {
            break;
        }

        cancel_pending(f, (uint16_t)i);
        f->is_pressed[i] = false;
        f->last_up_ns[i] = now_ns;

        released[count++] = (uint16_t)i;
    }

    return count;
}
