// SPDX-License-Identifier: MIT

#ifndef G915FIX_LOG_H
#define G915FIX_LOG_H

#include <stdbool.h>

typedef enum {
    LOG_ERROR = 0,
    LOG_WARN = 1,
    LOG_INFO = 2,
    LOG_DEBUG = 3
} log_level;

void log_set_level(log_level level);
log_level log_get_level(void);
void log_msg(log_level level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
bool log_level_from_name(const char *name, log_level *level);

#endif
