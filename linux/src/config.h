// SPDX-License-Identifier: MIT

#ifndef G915FIX_CONFIG_H
#define G915FIX_CONFIG_H

#include <stdbool.h>
#include <stddef.h>

#include "filter.h"
#include "log.h"

typedef struct {
    char *token;
    double ms;
} config_threshold;

typedef struct {
    filter_mode mode;
    double threshold_ms;

    // Device name substring (case-insensitive) used when no explicit device
    // path is configured.
    char *match;

    // Live cumulative stats file for the heatmap dashboard. Empty means auto:
    // /run/g915fix/stats.json as root, $XDG_RUNTIME_DIR/g915fix/stats.json as a
    // user. "none" disables it.
    char *stats_file;

    // Explicit device paths; when non-empty, Match is ignored.
    char **devices;
    size_t device_count;

    // Excluded key tokens, resolved through keycode_resolve().
    char **excludes;
    size_t exclude_count;

    config_threshold *thresholds;
    size_t threshold_count;

    bool burst_bypass;
    bool led_sync;
    bool keyboard_only;
    log_level level;
} config;

void config_init(config *c);
void config_free(config *c);

// Returns false only when the file was requested (required) and could not be
// read. Syntax problems are reported and skipped.
bool config_load(config *c, const char *path, bool required);

void config_set_match(config *c, const char *value);
void config_set_stats_file(config *c, const char *value);
void config_add_device(config *c, const char *value);
void config_add_exclude_list(config *c, const char *value);
void config_add_threshold(config *c, const char *token, double ms);
bool config_parse_mode(const char *value, filter_mode *mode);
const char *config_mode_name(filter_mode mode);

#endif
