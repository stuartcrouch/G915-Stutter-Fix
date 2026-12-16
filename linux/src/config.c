// SPDX-License-Identifier: MIT

#include "config.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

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

static char *xstrdup(const char *value)
{
    char *copy = strdup(value != NULL ? value : "");
    if (copy == NULL) {
        fprintf(stderr, "g915fix: out of memory\n");
        exit(1);
    }
    return copy;
}

static char **list_append(char **list, size_t *count, const char *value)
{
    char **grown = realloc(list, (*count + 1) * sizeof(*list));
    if (grown == NULL) {
        fprintf(stderr, "g915fix: out of memory\n");
        exit(1);
    }
    grown[*count] = xstrdup(value);
    *count += 1;
    return grown;
}

static void list_free(char **list, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        free(list[i]);
    }
    free(list);
}

static bool parse_bool(const char *value, bool *out)
{
    if (strcasecmp(value, "true") == 0 || strcasecmp(value, "yes") == 0 ||
        strcasecmp(value, "on") == 0 || strcmp(value, "1") == 0) {
        *out = true;
        return true;
    }
    if (strcasecmp(value, "false") == 0 || strcasecmp(value, "no") == 0 ||
        strcasecmp(value, "off") == 0 || strcmp(value, "0") == 0) {
        *out = false;
        return true;
    }
    return false;
}

static bool parse_double(const char *value, double *out)
{
    char *end = NULL;
    errno = 0;
    double parsed = strtod(value, &end);
    if (errno != 0 || end == value || *end != '\0' || parsed <= 0.0) {
        return false;
    }
    *out = parsed;
    return true;
}

static void strip_comment(char *line)
{
    bool quoted = false;
    for (char *p = line; *p != '\0'; p++) {
        if (*p == '"') {
            quoted = !quoted;
        } else if (!quoted && (*p == '#' || *p == ';')) {
            // A comment starts at # or ; only at the beginning of the line or
            // after whitespace, so a value such as "a#b" survives.
            if (p == line || isspace((unsigned char)p[-1])) {
                *p = '\0';
                return;
            }
        }
    }
}

static void unquote(char *value)
{
    size_t len = strlen(value);
    if (len >= 2 && value[0] == '"' && value[len - 1] == '"') {
        memmove(value, value + 1, len - 2);
        value[len - 2] = '\0';
    }
}

void config_init(config *c)
{
    memset(c, 0, sizeof(*c));
    c->mode = FILTER_MODE_REPRESS;
    c->threshold_ms = 28.0;
    c->match = xstrdup("G915");
    c->stats_file = xstrdup("none");
    c->led_sync = true;
    c->keyboard_only = true;
    c->level = LOG_INFO;
    c->game_mode = FILTER_MODE_OFF;

    // Same everyday exclusions as the Windows defaults.
    config_add_exclude_list(c, "Back");
    config_add_exclude_list(c, "Return");
}

void config_free(config *c)
{
    free(c->match);
    c->match = NULL;
    free(c->stats_file);
    c->stats_file = NULL;
    list_free(c->devices, c->device_count);
    c->devices = NULL;
    c->device_count = 0;
    list_free(c->excludes, c->exclude_count);
    c->excludes = NULL;
    c->exclude_count = 0;
    list_free(c->game_processes, c->game_process_count);
    c->game_processes = NULL;
    c->game_process_count = 0;
    for (size_t i = 0; i < c->threshold_count; i++) {
        free(c->thresholds[i].token);
    }
    free(c->thresholds);
    c->thresholds = NULL;
    c->threshold_count = 0;
}

void config_set_match(config *c, const char *value)
{
    free(c->match);
    c->match = xstrdup(value);
}

void config_set_stats_file(config *c, const char *value)
{
    free(c->stats_file);
    c->stats_file = xstrdup(value);
}

void config_add_device(config *c, const char *value)
{
    c->devices = list_append(c->devices, &c->device_count, value);
}

void config_add_exclude_list(config *c, const char *value)
{
    char buffer[256];
    snprintf(buffer, sizeof(buffer), "%s", value != NULL ? value : "");

    if (strcasecmp(buffer, "none") == 0 || strcmp(buffer, "-") == 0) {
        list_free(c->excludes, c->exclude_count);
        c->excludes = NULL;
        c->exclude_count = 0;
        return;
    }

    char *saveptr = NULL;
    for (char *token = strtok_r(buffer, ", \t", &saveptr); token != NULL;
         token = strtok_r(NULL, ", \t", &saveptr)) {
        trim(token);
        if (token[0] != '\0') {
            c->excludes = list_append(c->excludes, &c->exclude_count, token);
        }
    }
}

void config_add_game_process_list(config *c, const char *value)
{
    char buffer[1024];
    snprintf(buffer, sizeof(buffer), "%s", value != NULL ? value : "");

    char *saveptr = NULL;
    for (char *token = strtok_r(buffer, ",", &saveptr); token != NULL;
         token = strtok_r(NULL, ",", &saveptr)) {
        trim(token);
        if (token[0] != '\0') {
            c->game_processes = list_append(c->game_processes, &c->game_process_count,
                                            token);
        }
    }
}

void config_add_threshold(config *c, const char *token, double ms)
{
    config_threshold *grown =
        realloc(c->thresholds, (c->threshold_count + 1) * sizeof(*c->thresholds));
    if (grown == NULL) {
        fprintf(stderr, "g915fix: out of memory\n");
        exit(1);
    }
    c->thresholds = grown;
    c->thresholds[c->threshold_count].token = xstrdup(token);
    c->thresholds[c->threshold_count].ms = ms;
    c->threshold_count++;
}

bool config_parse_mode(const char *value, filter_mode *mode)
{
    if (strcasecmp(value, "repress") == 0 || strcasecmp(value, "BlockRepress") == 0) {
        *mode = FILTER_MODE_REPRESS;
        return true;
    }
    if (strcasecmp(value, "release") == 0 || strcasecmp(value, "BlockRelease") == 0) {
        *mode = FILTER_MODE_RELEASE;
        return true;
    }
    if (strcasecmp(value, "off") == 0 || strcasecmp(value, "passthrough") == 0 ||
        strcasecmp(value, "none") == 0) {
        *mode = FILTER_MODE_OFF;
        return true;
    }
    return false;
}

const char *config_mode_name(filter_mode mode)
{
    if (mode == FILTER_MODE_RELEASE) {
        return "BlockRelease";
    }
    if (mode == FILTER_MODE_OFF) {
        return "off";
    }
    return "BlockRepress";
}

static void parse_line(config *c, char *line, int number)
{
    strip_comment(line);
    trim(line);
    if (line[0] == '\0') {
        return;
    }

    char *equals = strchr(line, '=');
    if (equals == NULL) {
        fprintf(stderr, "g915fix: config line %d: expected key = value\n", number);
        return;
    }

    *equals = '\0';
    char *key = line;
    char *value = equals + 1;
    trim(key);
    trim(value);
    unquote(value);

    if (strcasecmp(key, "mode") == 0 || strcasecmp(key, "FilterMode") == 0) {
        if (!config_parse_mode(value, &c->mode)) {
            fprintf(stderr, "g915fix: config line %d: unknown mode '%s'\n", number, value);
        }
    } else if (strcasecmp(key, "threshold_ms") == 0 ||
               strcasecmp(key, "MinRepeatIntervalMs") == 0) {
        if (!parse_double(value, &c->threshold_ms)) {
            fprintf(stderr, "g915fix: config line %d: invalid threshold '%s'\n", number, value);
        }
    } else if (strcasecmp(key, "match") == 0 ||
               strcasecmp(key, "DeviceNameMatch") == 0) {
        config_set_match(c, value);
    } else if (strcasecmp(key, "stats_file") == 0 ||
               strcasecmp(key, "statsfile") == 0) {
        config_set_stats_file(c, value);
    } else if (strcasecmp(key, "device") == 0) {
        config_add_device(c, value);
    } else if (strcasecmp(key, "exclude") == 0 ||
               strcasecmp(key, "ExcludedKeys") == 0) {
        config_add_exclude_list(c, value);
    } else if (strcasecmp(key, "game_processes") == 0 ||
               strcasecmp(key, "GameProcesses") == 0) {
        config_add_game_process_list(c, value);
    } else if (strcasecmp(key, "game_mode") == 0 ||
               strcasecmp(key, "GameMode") == 0) {
        if (!config_parse_mode(value, &c->game_mode)) {
            fprintf(stderr, "g915fix: config line %d: unknown game_mode '%s'\n",
                    number, value);
        }
    } else if (strncasecmp(key, "threshold.", 10) == 0) {
        double ms = 0.0;
        if (parse_double(value, &ms)) {
            config_add_threshold(c, key + 10, ms);
        } else {
            fprintf(stderr, "g915fix: config line %d: invalid threshold '%s'\n", number, value);
        }
    } else if (strcasecmp(key, "burst_bypass") == 0 ||
               strcasecmp(key, "BurstBypass") == 0) {
        if (!parse_bool(value, &c->burst_bypass)) {
            fprintf(stderr, "g915fix: config line %d: invalid boolean '%s'\n", number, value);
        }
    } else if (strcasecmp(key, "led_sync") == 0) {
        if (!parse_bool(value, &c->led_sync)) {
            fprintf(stderr, "g915fix: config line %d: invalid boolean '%s'\n", number, value);
        }
    } else if (strcasecmp(key, "keyboard_only") == 0) {
        if (!parse_bool(value, &c->keyboard_only)) {
            fprintf(stderr, "g915fix: config line %d: invalid boolean '%s'\n", number, value);
        }
    } else if (strcasecmp(key, "log_level") == 0 ||
               strcasecmp(key, "LogLevel") == 0) {
        if (!log_level_from_name(value, &c->level)) {
            fprintf(stderr, "g915fix: config line %d: unknown log level '%s'\n", number, value);
        }
    } else {
        fprintf(stderr, "g915fix: config line %d: unknown setting '%s' (ignored)\n",
                number, key);
    }
}

bool config_load(config *c, const char *path, bool required)
{
    FILE *file = fopen(path, "r");
    if (file == NULL) {
        if (required) {
            fprintf(stderr, "g915fix: cannot read config %s: %s\n", path, strerror(errno));
            return false;
        }
        return true;
    }

    char *line = NULL;
    size_t capacity = 0;
    int number = 0;
    ssize_t length;
    while ((length = getline(&line, &capacity, file)) >= 0) {
        (void)length;
        number++;
        parse_line(c, line, number);
    }

    free(line);
    fclose(file);
    return true;
}
