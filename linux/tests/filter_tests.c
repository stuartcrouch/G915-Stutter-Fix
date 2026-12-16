// SPDX-License-Identifier: MIT
//
// Unit tests for the debounce engine. Time is plain nanoseconds, so the exact
// Windows/macOS sequences can be replayed without touching any device.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "filter.h"

static int failures;

#define CHECK(condition)                                                       \
    do {                                                                       \
        if (!(condition)) {                                                    \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            failures++;                                                        \
        }                                                                      \
    } while (0)

static uint64_t ms(uint64_t value)
{
    return value * 1000000ULL;
}

static filter_result press(filter *f, uint16_t code, uint64_t at)
{
    return filter_key(f, code, 1, ms(at));
}

static filter_result release(filter *f, uint16_t code, uint64_t at)
{
    return filter_key(f, code, 0, ms(at));
}

static void test_repress_clean_tap(void)
{
    filter *f = filter_create(FILTER_MODE_REPRESS, 28.0);
    CHECK(press(f, KEY_A, 1000).action == FILTER_PASS);
    CHECK(release(f, KEY_A, 1050).action == FILTER_PASS);
    CHECK(press(f, KEY_A, 1200).action == FILTER_PASS);
    CHECK(release(f, KEY_A, 1250).action == FILTER_PASS);
    filter_destroy(f);
}

static void test_repress_double_press(void)
{
    filter *f = filter_create(FILTER_MODE_REPRESS, 28.0);

    CHECK(press(f, KEY_SPACE, 1000).action == FILTER_PASS);
    CHECK(release(f, KEY_SPACE, 1004).action == FILTER_PASS);

    // Four milliseconds after the release: hardware chatter, not a human.
    filter_result bounce = press(f, KEY_SPACE, 1008);
    CHECK(bounce.action == FILTER_DROP);
    CHECK(bounce.gap_ns == ms(4));
    CHECK(release(f, KEY_SPACE, 1012).action == FILTER_DROP); // paired release

    // The next genuine press is not swallowed by the dropped pair.
    CHECK(press(f, KEY_SPACE, 1100).action == FILTER_PASS);
    CHECK(release(f, KEY_SPACE, 1120).action == FILTER_PASS);

    filter_destroy(f);
}

static void test_repress_autorepeat(void)
{
    filter *f = filter_create(FILTER_MODE_REPRESS, 28.0);

    CHECK(press(f, KEY_A, 1000).action == FILTER_PASS);
    CHECK(filter_key(f, KEY_A, 2, ms(1100)).action == FILTER_PASS);
    CHECK(filter_key(f, KEY_A, 2, ms(1200)).action == FILTER_PASS);
    CHECK(release(f, KEY_A, 1300).action == FILTER_PASS);

    filter_destroy(f);
}

static void test_repress_per_key_threshold(void)
{
    filter *f = filter_create(FILTER_MODE_REPRESS, 28.0);
    filter_set_threshold(f, KEY_SPACE, 100.0);

    CHECK(press(f, KEY_SPACE, 1000).action == FILTER_PASS);
    CHECK(release(f, KEY_SPACE, 1004).action == FILTER_PASS);
    CHECK(press(f, KEY_SPACE, 1050).action == FILTER_DROP); // 46 ms, under 100

    CHECK(press(f, KEY_A, 2000).action == FILTER_PASS);
    CHECK(release(f, KEY_A, 2004).action == FILTER_PASS);
    CHECK(press(f, KEY_A, 2050).action == FILTER_PASS); // 46 ms, over 28

    filter_destroy(f);
}

static void test_repress_excluded(void)
{
    filter *f = filter_create(FILTER_MODE_REPRESS, 28.0);
    filter_set_excluded(f, KEY_ENTER, true);

    CHECK(press(f, KEY_ENTER, 1000).action == FILTER_PASS);
    CHECK(release(f, KEY_ENTER, 1004).action == FILTER_PASS);
    CHECK(press(f, KEY_ENTER, 1008).action == FILTER_PASS); // never debounced
    CHECK(release(f, KEY_ENTER, 1012).action == FILTER_PASS);

    filter_destroy(f);
}

static void test_release_quick_tap_defers(void)
{
    filter *f = filter_create(FILTER_MODE_RELEASE, 28.0);

    CHECK(press(f, KEY_SPACE, 1000).action == FILTER_PASS);
    filter_result up = release(f, KEY_SPACE, 1005);
    CHECK(up.action == FILTER_DEFER_UP);
    CHECK(up.delay_ns == ms(28));

    uint64_t deadline = 0;
    CHECK(filter_next_deadline(f, &deadline));
    CHECK(deadline == ms(1033));

    uint16_t released[4];
    CHECK(filter_expire(f, ms(1032), released, 4) == 0);
    CHECK(filter_expire(f, ms(1033), released, 4) == 1);
    CHECK(released[0] == KEY_SPACE);
    CHECK(!filter_next_deadline(f, &deadline));

    // The key is up again, so a new tap starts over.
    CHECK(press(f, KEY_SPACE, 1100).action == FILTER_PASS);

    filter_destroy(f);
}

static void test_release_bounce_keeps_key_held(void)
{
    filter *f = filter_create(FILTER_MODE_RELEASE, 28.0);

    CHECK(press(f, KEY_SPACE, 1000).action == FILTER_PASS);

    filter_result up = release(f, KEY_SPACE, 1004);
    CHECK(up.action == FILTER_DEFER_UP);

    filter_result bounce = press(f, KEY_SPACE, 1008);
    CHECK(bounce.action == FILTER_DROP);
    CHECK(bounce.cancelled_pending);
    CHECK(bounce.gap_ns == ms(4));

    // The key is still logically down; the next release is deferred again.
    filter_result final_up = release(f, KEY_SPACE, 1060);
    CHECK(final_up.action == FILTER_DEFER_UP);

    uint16_t released[4];
    CHECK(filter_expire(f, ms(1088), released, 4) == 1);
    CHECK(released[0] == KEY_SPACE);

    filter_destroy(f);
}

static void test_release_unmatched_release_passes(void)
{
    filter *f = filter_create(FILTER_MODE_RELEASE, 28.0);

    // A release with no press (e.g. held across a daemon restart) must not be
    // deferred into an unmatched synthetic release.
    CHECK(release(f, KEY_A, 1000).action == FILTER_PASS);

    filter_destroy(f);
}

static void test_release_repeat_cancels_pending(void)
{
    filter *f = filter_create(FILTER_MODE_RELEASE, 28.0);

    CHECK(press(f, KEY_A, 1000).action == FILTER_PASS);
    CHECK(release(f, KEY_A, 1005).action == FILTER_DEFER_UP);
    filter_result repeat = filter_key(f, KEY_A, 2, ms(1010));
    CHECK(repeat.action == FILTER_PASS);
    CHECK(repeat.cancelled_pending);

    uint16_t released[4];
    CHECK(filter_expire(f, ms(2000), released, 4) == 0);

    filter_destroy(f);
}

static void test_release_burst_bypass(void)
{
    filter *f = filter_create(FILTER_MODE_RELEASE, 28.0);
    filter_set_burst_bypass(f, true);

    // Three key-downs inside 50 ms trip the bypass (two sub-25 ms gaps).
    CHECK(press(f, KEY_A, 1000).action == FILTER_PASS);
    CHECK(press(f, KEY_B, 1010).action == FILTER_PASS);
    CHECK(press(f, KEY_C, 1020).action == FILTER_PASS);

    // A release that would normally be deferred goes straight through.
    filter_result up = release(f, KEY_C, 1025);
    CHECK(up.action == FILTER_PASS);

    // A repeated character in the burst is not treated as chatter.
    CHECK(press(f, KEY_C, 1030).action == FILTER_PASS);
    CHECK(release(f, KEY_C, 1035).action == FILTER_PASS);

    // A human-speed gap ends the burst; releases are deferred again.
    CHECK(press(f, KEY_A, 1200).action == FILTER_PASS);
    filter_result slow_up = release(f, KEY_A, 1204);
    CHECK(slow_up.action == FILTER_DEFER_UP);
    filter_result slow_bounce = press(f, KEY_A, 1208);
    CHECK(slow_bounce.action == FILTER_DROP);
    CHECK(slow_bounce.cancelled_pending);

    filter_destroy(f);
}

static void test_expire_multiple_and_buffer_limit(void)
{
    filter *f = filter_create(FILTER_MODE_RELEASE, 28.0);

    CHECK(press(f, KEY_A, 1000).action == FILTER_PASS);
    CHECK(press(f, KEY_B, 1001).action == FILTER_PASS);
    CHECK(release(f, KEY_A, 1005).action == FILTER_DEFER_UP);
    CHECK(release(f, KEY_B, 1006).action == FILTER_DEFER_UP);

    uint16_t released[1];
    CHECK(filter_expire(f, ms(1100), released, 1) == 1);
    CHECK(filter_expire(f, ms(1100), released, 1) == 1);
    CHECK(filter_expire(f, ms(1100), released, 1) == 0);

    filter_destroy(f);
}

static void test_off_mode_passes_everything(void)
{
    filter *f = filter_create(FILTER_MODE_OFF, 28.0);
    CHECK(press(f, KEY_SPACE, 1000).action == FILTER_PASS);
    CHECK(release(f, KEY_SPACE, 1004).action == FILTER_PASS);
    CHECK(press(f, KEY_SPACE, 1008).action == FILTER_PASS); // not swallowed
    CHECK(release(f, KEY_SPACE, 1012).action == FILTER_PASS);
    filter_destroy(f);
}

static void test_set_mode_resets_state(void)
{
    filter *f = filter_create(FILTER_MODE_RELEASE, 28.0);
    CHECK(press(f, KEY_SPACE, 1000).action == FILTER_PASS);
    CHECK(release(f, KEY_SPACE, 1005).action == FILTER_DEFER_UP);

    // Switching modes must drop a pending deferred release and start clean.
    filter_set_mode(f, FILTER_MODE_OFF);
    uint64_t deadline;
    CHECK(!filter_next_deadline(f, &deadline));
    CHECK(press(f, KEY_SPACE, 1008).action == FILTER_PASS);
    CHECK(release(f, KEY_SPACE, 1012).action == FILTER_PASS);
    CHECK(press(f, KEY_SPACE, 1016).action == FILTER_PASS); // off: no swallow

    filter_set_mode(f, FILTER_MODE_REPRESS);
    CHECK(press(f, KEY_SPACE, 1100).action == FILTER_PASS);
    CHECK(release(f, KEY_SPACE, 1104).action == FILTER_PASS);
    CHECK(press(f, KEY_SPACE, 1108).action == FILTER_DROP);

    filter_destroy(f);
}

static void test_reset(void)
{
    filter *f = filter_create(FILTER_MODE_RELEASE, 28.0);
    CHECK(press(f, KEY_A, 1000).action == FILTER_PASS);
    CHECK(release(f, KEY_A, 1004).action == FILTER_DEFER_UP);

    filter_reset(f);
    uint64_t deadline;
    CHECK(!filter_next_deadline(f, &deadline));
    CHECK(press(f, KEY_A, 1010).action == FILTER_PASS);

    filter_destroy(f);
}

int main(void)
{
    test_repress_clean_tap();
    test_repress_double_press();
    test_repress_autorepeat();
    test_repress_per_key_threshold();
    test_repress_excluded();
    test_release_quick_tap_defers();
    test_release_bounce_keeps_key_held();
    test_release_unmatched_release_passes();
    test_release_repeat_cancels_pending();
    test_release_burst_bypass();
    test_expire_multiple_and_buffer_limit();
    test_off_mode_passes_everything();
    test_set_mode_resets_state();
    test_reset();

    if (failures != 0) {
        fprintf(stderr, "%d test(s) failed\n", failures);
        return 1;
    }

    printf("filter_tests: all tests passed\n");
    return 0;
}
