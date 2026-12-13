// SPDX-License-Identifier: MIT

#ifndef G915FIX_KEYNAMES_H
#define G915FIX_KEYNAMES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Returns the canonical name for a code ("SPACE", "BTN_LEFT") or NULL.
const char *keycode_name(uint16_t code);

// Accepts "SPACE", "KEY_SPACE", "BTN_LEFT", a decimal code or a 0x-prefixed
// code, case-insensitively. Returns false when the name is unknown.
bool keycode_from_name(const char *name, uint16_t *code);

// Resolves a config token to one or two codes. Generic names expand:
// "ctrl" -> left + right control, "shift", "alt" and "meta" likewise. Common
// Windows/macOS spellings ("Back", "Return") and mouse names ("Left") are
// accepted as aliases. Returns 0 when the token is unknown.
size_t keycode_resolve(const char *token, uint16_t codes[2]);

#endif
