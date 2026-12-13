// SPDX-License-Identifier: MIT
//
// Key-name parsing is user-facing config surface, so pin the aliases and the
// ambiguous names here.

#include <linux/input-event-codes.h>
#include <stdio.h>
#include <string.h>

#include "keynames.h"

static int failures;

#define CHECK(condition)                                                       \
    do {                                                                       \
        if (!(condition)) {                                                    \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            failures++;                                                        \
        }                                                                      \
    } while (0)

static void test_canonical_names(void)
{
    CHECK(strcmp(keycode_name(KEY_SPACE), "SPACE") == 0);
    CHECK(strcmp(keycode_name(KEY_ENTER), "ENTER") == 0);
    CHECK(strcmp(keycode_name(KEY_LEFTCTRL), "LEFTCTRL") == 0);
    CHECK(strcmp(keycode_name(BTN_LEFT), "BTN_LEFT") == 0);
    CHECK(keycode_name(0xfff) == NULL);
}

static void test_lookup(void)
{
    uint16_t code = 0;

    CHECK(keycode_from_name("SPACE", &code) && code == KEY_SPACE);
    CHECK(keycode_from_name("space", &code) && code == KEY_SPACE);
    CHECK(keycode_from_name("KEY_SPACE", &code) && code == KEY_SPACE);
    CHECK(keycode_from_name("57", &code) && code == KEY_SPACE);
    CHECK(keycode_from_name("0x39", &code) && code == KEY_SPACE);
    CHECK(keycode_from_name("Enter", &code) && code == KEY_ENTER);
    CHECK(keycode_from_name("BTN_LEFT", &code) && code == BTN_LEFT);
    CHECK(keycode_from_name("btn_left", &code) && code == BTN_LEFT);
    CHECK(keycode_from_name("LEFT", &code) && code == KEY_LEFT);
    CHECK(keycode_from_name("BTN_0", &code) && code == BTN_0);
    CHECK(keycode_from_name("0", &code) && code == KEY_0);
    CHECK(!keycode_from_name("NOT_A_KEY", &code));
    CHECK(!keycode_from_name("", &code));
}

static void test_aliases(void)
{
    uint16_t codes[2] = {0, 0};

    CHECK(keycode_resolve("Back", codes) == 1 && codes[0] == KEY_BACKSPACE);
    CHECK(keycode_resolve("Return", codes) == 1 && codes[0] == KEY_ENTER);
    CHECK(keycode_resolve("Escape", codes) == 1 && codes[0] == KEY_ESC);
    CHECK(keycode_resolve("PgUp", codes) == 1 && codes[0] == KEY_PAGEUP);

    CHECK(keycode_resolve("Ctrl", codes) == 2);
    CHECK(codes[0] == KEY_LEFTCTRL && codes[1] == KEY_RIGHTCTRL);
    CHECK(keycode_resolve("SHIFT", codes) == 2);
    CHECK(codes[0] == KEY_LEFTSHIFT && codes[1] == KEY_RIGHTSHIFT);
    CHECK(keycode_resolve("Alt", codes) == 2);
    CHECK(codes[0] == KEY_LEFTALT && codes[1] == KEY_RIGHTALT);

    CHECK(keycode_resolve("Num5", codes) == 1 && codes[0] == KEY_KP5);
    CHECK(keycode_resolve("XButton1", codes) == 1 && codes[0] == BTN_SIDE);
    CHECK(keycode_resolve("W", codes) == 1 && codes[0] == KEY_W);
    CHECK(keycode_resolve("Nope", codes) == 0);
}

int main(void)
{
    test_canonical_names();
    test_lookup();
    test_aliases();

    if (failures != 0) {
        fprintf(stderr, "%d test(s) failed\n", failures);
        return 1;
    }
    printf("keynames_tests: all tests passed\n");
    return 0;
}
