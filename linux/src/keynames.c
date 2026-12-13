// SPDX-License-Identifier: MIT

#include "keynames.h"

#include <ctype.h>
#include <errno.h>
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "filter.h"
#include "keynames_table.h"

static void trim(char *text)
{
    char *start = text;
    while (*start != '\0' && isspace((unsigned char)*start)) {
        start++;
    }
    if (start != text) {
        memmove(text, start, strlen(start) + 1);
    }

    size_t len = strlen(text);
    while (len > 0 && isspace((unsigned char)text[len - 1])) {
        text[--len] = '\0';
    }
}

const char *keycode_name(uint16_t code)
{
    if (code >= FILTER_KEY_COUNT) {
        return NULL;
    }
    return key_names[code];
}

bool keycode_from_name(const char *name, uint16_t *code)
{
    char buffer[64];
    if (name == NULL) {
        return false;
    }

    snprintf(buffer, sizeof(buffer), "%s", name);
    trim(buffer);
    if (buffer[0] == '\0') {
        return false;
    }

    char *end = NULL;
    // Numeric escape hatch: "57" and "0x39". A single digit is left to the
    // name table so `exclude = 0` means the 0 key, not KEY_RESERVED.
    bool numeric = false;
    if (buffer[0] == '0' && (buffer[1] == 'x' || buffer[1] == 'X')) {
        numeric = true;
    } else if (isdigit((unsigned char)buffer[0]) && strlen(buffer) > 1) {
        numeric = true;
    }

    if (numeric) {
        errno = 0;
        unsigned long value = strtoul(buffer, &end, 0);
        if (errno == 0 && end != buffer && *end == '\0' && value <= 0xFFFF) {
            if (code != NULL) {
                *code = (uint16_t)value;
            }
            return true;
        }
    }

    const char *lookup = buffer;
    if (strncasecmp(lookup, "KEY_", 4) == 0) {
        lookup += 4;
    }

    for (size_t i = 1; i < FILTER_KEY_COUNT; i++) {
        const char *candidate = key_names[i];
        if (candidate == NULL) {
            continue;
        }
        if (strcasecmp(candidate, lookup) == 0) {
            if (code != NULL) {
                *code = (uint16_t)i;
            }
            return true;
        }
    }

    return false;
}

struct alias {
    const char *name;
    uint16_t first;
    uint16_t second;
};

static const struct alias aliases[] = {
    {"BACK", KEY_BACKSPACE, 0},
    {"RETURN", KEY_ENTER, 0},
    {"ESCAPE", KEY_ESC, 0},
    {"DEL", KEY_DELETE, 0},
    {"INS", KEY_INSERT, 0},
    {"PGUP", KEY_PAGEUP, 0},
    {"PGDN", KEY_PAGEDOWN, 0},
    {"SPACEBAR", KEY_SPACE, 0},
    {"CTRL", KEY_LEFTCTRL, KEY_RIGHTCTRL},
    {"CONTROL", KEY_LEFTCTRL, KEY_RIGHTCTRL},
    {"SHIFT", KEY_LEFTSHIFT, KEY_RIGHTSHIFT},
    {"ALT", KEY_LEFTALT, KEY_RIGHTALT},
    {"WIN", KEY_LEFTMETA, KEY_RIGHTMETA},
    {"META", KEY_LEFTMETA, KEY_RIGHTMETA},
    {"SUPER", KEY_LEFTMETA, KEY_RIGHTMETA},
    {"LBUTTON", BTN_LEFT, 0},
    {"RBUTTON", BTN_RIGHT, 0},
    {"MBUTTON", BTN_MIDDLE, 0},
    {"XBUTTON1", BTN_SIDE, 0},
    {"XBUTTON2", BTN_EXTRA, 0},
    {"MOUSE_LEFT", BTN_LEFT, 0},
    {"MOUSE_RIGHT", BTN_RIGHT, 0},
    {"MOUSE_MIDDLE", BTN_MIDDLE, 0},
    {"NUM0", KEY_KP0, 0},
    {"NUM1", KEY_KP1, 0},
    {"NUM2", KEY_KP2, 0},
    {"NUM3", KEY_KP3, 0},
    {"NUM4", KEY_KP4, 0},
    {"NUM5", KEY_KP5, 0},
    {"NUM6", KEY_KP6, 0},
    {"NUM7", KEY_KP7, 0},
    {"NUM8", KEY_KP8, 0},
    {"NUM9", KEY_KP9, 0},
};

size_t keycode_resolve(const char *token, uint16_t codes[2])
{
    char buffer[64];
    if (token == NULL) {
        return 0;
    }

    snprintf(buffer, sizeof(buffer), "%s", token);
    trim(buffer);
    if (buffer[0] == '\0') {
        return 0;
    }

    for (size_t i = 0; i < sizeof(aliases) / sizeof(aliases[0]); i++) {
        if (strcasecmp(buffer, aliases[i].name) == 0) {
            codes[0] = aliases[i].first;
            codes[1] = aliases[i].second;
            return aliases[i].second == 0 ? 1 : 2;
        }
    }

    uint16_t code = 0;
    if (!keycode_from_name(buffer, &code)) {
        return 0;
    }

    codes[0] = code;
    return 1;
}
