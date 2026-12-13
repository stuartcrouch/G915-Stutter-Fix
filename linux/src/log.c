// SPDX-License-Identifier: MIT

#include "log.h"

#include <stdarg.h>
#include <stdio.h>
#include <strings.h>

static log_level current_level = LOG_INFO;

void log_set_level(log_level level)
{
    current_level = level;
}

log_level log_get_level(void)
{
    return current_level;
}

void log_msg(log_level level, const char *fmt, ...)
{
    if (level > current_level) {
        return;
    }

    static const char *const labels[] = {"error", "warn", "info", "debug"};
    fprintf(stderr, "g915fix: %s: ", labels[level]);

    va_list args;
    va_start(args, fmt);
    vfprintf(stderr, fmt, args);
    va_end(args);
    fputc('\n', stderr);
    fflush(stderr);
}

bool log_level_from_name(const char *name, log_level *level)
{
    if (name == NULL || level == NULL) {
        return false;
    }

    if (strcasecmp(name, "error") == 0) {
        *level = LOG_ERROR;
    } else if (strcasecmp(name, "warn") == 0 || strcasecmp(name, "warning") == 0) {
        *level = LOG_WARN;
    } else if (strcasecmp(name, "info") == 0) {
        *level = LOG_INFO;
    } else if (strcasecmp(name, "debug") == 0 || strcasecmp(name, "trace") == 0) {
        *level = LOG_DEBUG;
    } else {
        return false;
    }
    return true;
}
